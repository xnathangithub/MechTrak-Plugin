#include "pch.h"
#include "AimDrill.h"
#include "bakkesmod/wrappers/kismet/SequenceWrapper.h"
#include "bakkesmod/wrappers/kismet/SequenceVariableWrapper.h"
#include "bakkesmod/wrappers/canvaswrapper.h"
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cctype>

// How a shot goes in the drill map:
//  1. Each frame after a touch, the ball's flight is simulated from its current position and velocity
//     (gravity, air drag, bounces off this map's floor, walls and ceiling) until it reaches the
//     backboard, and drawn: purple, then green or red once it's called.
//  2. 0.05 s after the touch it's called, and the prediction is frozen: a hit if the drawn ball outline
//     (the ball's full size where it meets the backboard) overlaps the purple target at all. What you
//     see is what's called; the map then counts whatever we call (step 3).
//  3. 0.45 s after the call the ball is moved into the target zone (hit) or the wall's miss zone
//     (miss). The map counts it, flashes the backboard green / red (map v6+) and drops the next ball.
//  4. The map teleports the car back but keeps its mid-air tilt, so the car is held level at its
//     spawn for a few frames.
namespace {
    using Clock = std::chrono::steady_clock;

    // -- This map's geometry (read from the map file) --
    struct Plane { Vector n; float d; };     // inward normal n, surface dot(n, x) = d
    const Plane kSurfaces[] = {
        { Vector(0, 0, 1),   0.6f },         // floor (map v13)
        { Vector(0, 0, -1), -1849.4f },      // ceiling
        { Vector(-1, 0, 0), -3963.8f },      // right wall (same width as v12)
        { Vector(1, 0, 0),  -3961.3f },      // left wall
        { Vector(0, -1, 0), -6352.0f },      // back wall
    };
    const float kBackboardY = -3422.0f;      // backboard face (map v13: actor Y -3447, 50 thick; the target stands about 30 uu in front of it)
    const float kTargetHalf = 320.f;         // map v13 target: 256-unit box at scale 2.5 = +-320 wide and tall, centred at Y -3393 (Kismet)
    const float kTargetFaceY = -3386.6f;     // its front face (Y scale 0.05 = 12.8 thick): the outline is drawn and judged here
    const float kMissZoneY = -3620.f;        // centre of the miss trigger (map v13: Y -3722..-3518, X +-3955): behind the backboard (back face -3472) and
                                             // far enough back that a ball parked on the target (radius ~93) doesn't touch it too
    const Vector kBallSpawn(0.f, 0.f, 1100.f);
    const Vector kCarRest(0.f, 2175.f, 18.f);      // the map's car spawn, at resting height on this floor
    const int kCarYaw = -16384;                    // facing the target wall

    // -- Ball physics --
    const float kGravity = -650.f;
    const float kDrag = 0.0305f;             // per second
    const float kStep = 1.f / 120.f;
    const float kMaxTime = 3.f;

    // -- Timing / calling --
    const float kCallDelay = 0.05f;          // after the touch (the hit has been applied by then)
    const float kFlashSeconds = 0.45f;       // path shown green / red before the shot is ended

    struct Sim {
        std::vector<Vector> path;
        std::vector<Vector> bounces;
        bool hitsBoard = false;
        Vector boardPoint;                   // where the ball touches the backboard face
        bool reachesFace = false;
        Vector facePoint;                    // the ball's centre where its front reaches the targets' face
    };

    Sim Simulate(Vector pos, Vector vel, Vector ang, float radius, float maxSpeed)
    {
        Sim sim;
        sim.path.push_back(pos);
        for (float t = 0.f; t < kMaxTime; t += kStep) {
            vel = vel + Vector(0, 0, kGravity * kStep) - vel * (kDrag * kStep);
            float sp = vel.magnitude();
            if (sp > maxSpeed) vel = vel * (maxSpeed / sp);
            Vector next = pos + vel * kStep;
            if (!sim.reachesFace && next.Y - radius <= kTargetFaceY) {
                float f = (pos.Y != next.Y) ? (pos.Y - (kTargetFaceY + radius)) / (pos.Y - next.Y) : 0.f;
                Vector c = pos + (next - pos) * std::clamp(f, 0.f, 1.f);
                sim.reachesFace = true;
                sim.facePoint = Vector(c.X, kTargetFaceY, c.Z);
            }
            if (next.Y - radius <= kBackboardY) {
                float f = (pos.Y != next.Y) ? (pos.Y - (kBackboardY + radius)) / (pos.Y - next.Y) : 0.f;
                Vector c = pos + (next - pos) * std::clamp(f, 0.f, 1.f);
                sim.path.push_back(c);
                sim.hitsBoard = true;
                sim.boardPoint = Vector(c.X, kBackboardY, c.Z);
                return sim;
            }
            for (const Plane& pl : kSurfaces) {
                float dist = Vector::dot(pl.n, next) - pl.d;
                float vn = Vector::dot(vel, pl.n);
                if (dist < radius && vn < 0.f) {
                    // Rocket League ball bounce: restitution 0.6, spin-aware friction (mu 0.285, Y 2.0)
                    next = next + pl.n * (radius - dist);
                    Vector vPerp = pl.n * vn;
                    Vector s = (vel - vPerp) + Vector::cross(ang, pl.n * (-radius));
                    float sMag = s.magnitude();
                    Vector dPara = sMag > 1e-3f ? s * (-(std::min)(1.f, 2.0f * std::fabs(vn) / sMag) * 0.285f) : Vector(0.f);
                    vel = vel - vPerp * 1.6f + dPara;
                    sim.bounces.push_back(next - pl.n * radius);
                }
            }
            pos = next;
            sim.path.push_back(pos);
        }
        return sim;
    }

    // -- Active target --
    // The map computes each new target spot into one Kismet vector (Y -3393): in the sequence
    // MT_PlaceTargetAtRndSpot_0 when the game starts, then in MT_PlaceTargetAtRndSpot_1 after every hit.
    // (Reading actors through the map's object variables doesn't work: GetActor is always null.)
    struct Target { bool found = false; Vector center; };

    bool InArena(const Vector& p) { return p.Z > 0.f && p.Z < 1849.f && std::fabs(p.X) < 3960.f; }

    void FindSpots(SequenceWrapper seq, bool& have0, Vector& v0, bool& have1, Vector& v1, int depth)
    {
        if (seq.IsNull() || depth > 8) return;
        std::string seqName = seq.GetObjName().ToString();
        bool s0 = seqName == "MT_PlaceTargetAtRndSpot_0", s1 = seqName == "MT_PlaceTargetAtRndSpot_1";
        if (s0 || s1) {
            ArrayWrapper<SequenceObjectWrapper> objs = seq.GetSequenceObjects();
            for (int i = 0; i < objs.Count(); i++) {
                SequenceObjectWrapper o = objs.Get(i);
                if (o.IsNull() || o.GetObjName().ToString() != "Vector") continue;   // SeqVar_Vector's default name
                Vector v = SequenceVariableWrapper(o.memory_address).GetVector();
                if (std::fabs(v.Y + 3393.f) > 30.f || !InArena(v)) continue;        // parking spots are at Z -1500
                if (s1) { have1 = true; v1 = v; } else { have0 = true; v0 = v; }
            }
        }
        ArrayWrapper<SequenceWrapper> nested = seq.GetNestedSequences();
        for (int i = 0; i < nested.Count(); i++) FindSpots(nested.Get(i), have0, v0, have1, v1, depth + 1);
    }

    Target FindActiveTarget(std::shared_ptr<GameWrapper> gw)
    {
        Target t;
        SequenceWrapper seq = gw->GetMainSequence();
        if (seq.IsNull()) return t;
        bool have0 = false, have1 = false; Vector v0, v1;
        FindSpots(seq, have0, v0, have1, v1, 0);
        if (have1) { t.found = true; t.center = v1; }        // the latest once you've hit once
        else if (have0) { t.found = true; t.center = v0; }
        return t;
    }

    // A hit when the drawn outline (a circle of the ball's radius around its centre where it reaches
    // the targets' face) overlaps the target square, seen face on
    bool CallHit(const Target& t, const Sim& sim, float radius)
    {
        if (!t.found || !sim.reachesFace) return false;
        float dx = (std::max)(0.f, std::fabs(sim.facePoint.X - t.center.X) - kTargetHalf);
        float dz = (std::max)(0.f, std::fabs(sim.facePoint.Z - t.center.Z) - kTargetHalf);
        return dx * dx + dz * dz < radius * radius;
    }

    struct State {
        bool primed = false;
        float lastTouch = 0.f;
        bool touchPending = false;           // set by the OnCarTouch post-hook
        bool haveLastPos = false;
        Vector lastPos;
        float ballRadius = 92.75f;
        // current shot
        bool flying = false;
        Clock::time_point touchAt;
        Sim sim;
        bool decided = false;
        bool callHit = false;
        Clock::time_point decidedAt;
        Target callTarget;
        bool ended = false;
        // after the shot is ended
        bool awaitingMap = false;            // waiting for the map to drop the next ball
        Clock::time_point movedAt;
        int carHoldFrames = 0;
        // Rocket League's reset ball: resting on the floor since restingSince
        bool resting = false;
        Clock::time_point restingSince;
        // after we lifted it to the drop spot
        bool lifted = false;
        Clock::time_point liftedAt;
    };
    State g;
    std::shared_ptr<CVarManagerWrapper> g_cvar;
    std::shared_ptr<GameWrapper> g_gw;
    std::function<void(bool)> g_onShot;

    void DrawCross(CanvasWrapper& canvas, Vector2F c, float r)
    {
        canvas.DrawLine(Vector2F{ c.X - r, c.Y - r }, Vector2F{ c.X + r, c.Y + r }, 3.f);
        canvas.DrawLine(Vector2F{ c.X - r, c.Y + r }, Vector2F{ c.X + r, c.Y - r }, 3.f);
    }

    void DrawPrediction(CanvasWrapper& canvas, std::shared_ptr<GameWrapper> gw)
    {
        const Sim& sim = g.sim;
        if (sim.path.size() < 2) return;
        CameraWrapper cam = gw->GetCamera();
        if (cam.IsNull()) return;
        Vector camLoc = cam.GetLocation();
        Vector fwd = RotatorToVector(cam.GetRotation());
        auto inFront = [&](const Vector& p) { return Vector::dot(p - camLoc, fwd) > 50.f; };
        if (!g.decided)
            canvas.SetColor(static_cast<char>(168), static_cast<char>(85), static_cast<char>(247), static_cast<char>(255));
        else if (g.callHit)
            canvas.SetColor(static_cast<char>(34), static_cast<char>(197), static_cast<char>(94), static_cast<char>(255));
        else
            canvas.SetColor(static_cast<char>(239), static_cast<char>(68), static_cast<char>(68), static_cast<char>(255));
        for (size_t i = 2; i < sim.path.size(); i += 2) {
            const Vector& a = sim.path[i - 2];
            const Vector& b = sim.path[i];
            if (inFront(a) && inFront(b)) canvas.DrawLine(canvas.ProjectF(a), canvas.ProjectF(b), 3.f);
        }
        for (const Vector& bp : sim.bounces)
            if (inFront(bp)) DrawCross(canvas, canvas.ProjectF(bp), 6.f);
        if (sim.reachesFace && inFront(sim.facePoint)) {
            // The ball's full size where it reaches the targets' face (what's judged), plus its centre
            canvas.SetColor(static_cast<char>(255), static_cast<char>(255), static_cast<char>(255), static_cast<char>(255));
            const int n = 32;
            for (int k = 0; k < n; k++) {
                float a0 = 6.2831853f * k / n, a1 = 6.2831853f * (k + 1) / n;
                Vector p0 = sim.facePoint + Vector(g.ballRadius * std::cos(a0), 0.f, g.ballRadius * std::sin(a0));
                Vector p1 = sim.facePoint + Vector(g.ballRadius * std::cos(a1), 0.f, g.ballRadius * std::sin(a1));
                if (inFront(p0) && inFront(p1)) canvas.DrawLine(canvas.ProjectF(p0), canvas.ProjectF(p1), 2.f);
            }
            DrawCross(canvas, canvas.ProjectF(sim.facePoint), 6.f);
        }
    }

    bool InDrillMap(std::shared_ptr<GameWrapper> gw)
    {
        if (!gw->IsInFreeplay()) return false;
        std::string map = gw->GetCurrentMap();
        std::transform(map.begin(), map.end(), map.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        return map.rfind("mechtrakaimdrill", 0) == 0;   // MechTrakAimDrill, MechTrakAimDrill_v1, ...
    }
}

void AimDrill::Register(std::shared_ptr<CVarManagerWrapper> cvarManager, std::shared_ptr<GameWrapper> gameWrapper)
{
    g_cvar = cvarManager;
    g_gw = gameWrapper;
    // After the game handles a car touching the ball (the plugin's own pre-hook on this event keeps working)
    gameWrapper->HookEventPost("Function TAGame.Ball_TA.OnCarTouch", [](std::string) { g.touchPending = true; });
}

void AimDrill::SetShotHandler(std::function<void(bool hit)> onShot) { g_onShot = std::move(onShot); }

void AimDrill::OnDraw(CanvasWrapper& canvas)
{
    auto gw = g_gw;
    if (!gw || !g_cvar) return;
    if (!InDrillMap(gw)) { g.primed = false; g.flying = false; g.haveLastPos = false; return; }
    ServerWrapper server = gw->GetCurrentGameState();
    if (server.IsNull()) server = gw->GetGameEventAsServer();
    if (server.IsNull()) return;
    BallWrapper ball = server.GetBall();
    if (ball.IsNull()) return;

    Vector pos = ball.GetLocation();
    Vector vel = ball.GetVelocity();
    float radius = ball.GetRadius() > 1.f ? ball.GetRadius() : 92.75f;
    float maxSpeed = ball.GetMaxLinearSpeed() > 1.f ? ball.GetMaxLinearSpeed() : 6000.f;
    g.ballRadius = radius;

    // A jump of the ball between frames is the map resetting it for a new shot
    if (g.haveLastPos && (pos - g.lastPos).magnitude() > 800.f) {
        g.flying = false;
        g.decided = false;
        g.sim = Sim();
    }

    // Rocket League's reset button puts back its own ball, still on the floor, and the map never
    // hears of it (nor of a dropped ball nobody hit, once it has stopped rolling). A ball resting
    // on the floor for half a second, with the car not at it, is lifted to the map's drop spot so
    // the next shot starts like any other. Nothing counts: no touch is involved.
    {
        CarWrapper car = gw->GetLocalCar();
        bool carAtBall = !car.IsNull() && (car.GetLocation() - pos).magnitude() < radius + 300.f;
        bool onFloor = pos.Z < radius + 30.f && vel.magnitude() < 5.f;
        if (!onFloor || carAtBall || g.flying) g.resting = false;
        else if (!g.resting) { g.resting = true; g.restingSince = Clock::now(); }
        else if (std::chrono::duration<float>(Clock::now() - g.restingSince).count() > 0.5f) {
            g.resting = false;
            ball.SetVelocity(Vector(0.f));
            ball.SetAngularVelocity(Vector(0.f), false);
            ball.SetLocation(kBallSpawn);
            pos = kBallSpawn;                // so our own move isn't taken for a reset next frame
            g.lifted = true;
            g.liftedAt = Clock::now();
        }
    }
    // If the lifted ball just hangs at the drop spot, the game froze it (it falls once touched)
    if (g.lifted && std::chrono::duration<float>(Clock::now() - g.liftedAt).count() > 1.f) {
        g.lifted = false;
        if ((pos - kBallSpawn).magnitude() < 5.f && vel.magnitude() < 1.f)
            g_cvar->log("[MechTrak] aim drill: the reset ball was lifted to the drop spot but didn't fall");
    }

    // After we ended a shot: once the map drops the next ball, hold the car level at its spawn
    if (g.awaitingMap) {
        float waited = std::chrono::duration<float>(Clock::now() - g.movedAt).count();
        if ((pos - kBallSpawn).magnitude() < 400.f) { g.awaitingMap = false; g.carHoldFrames = 15; }
        else if (waited > 1.5f) {
            g.awaitingMap = false;
            g_cvar->log("[MechTrak] aim drill: the map didn't take the ended shot within 1.5 s");
        }
    }
    if (g.carHoldFrames > 0) {
        g.carHoldFrames--;
        CarWrapper car = gw->GetLocalCar();
        if (!car.IsNull()) {
            car.SetLocation(kCarRest);
            car.SetRotation(Rotator(0, kCarYaw, 0));
            car.SetVelocity(Vector(0.f));
            car.SetAngularVelocity(Vector(0.f), false);
        }
    }

    // A new touch starts a shot
    float touch = ball.GetLastTouchTime();
    bool touched = g.touchPending;
    g.touchPending = false;
    if (!g.primed) { g.primed = true; g.lastTouch = touch; touched = false; }
    else if (touch != g.lastTouch) { g.lastTouch = touch; touched = true; }
    // Resetting the shot can change the touch time (or fire OnCarTouch) with the car nowhere near
    // the ball: that isn't a shot, so it must not end up counted as a miss
    if (touched) {
        CarWrapper car = gw->GetLocalCar();
        if (!car.IsNull() && (car.GetLocation() - pos).magnitude() > radius + 500.f) touched = false;
    }
    if (touched) {
        g.flying = true;
        g.touchAt = Clock::now();
        g.decided = false;
        g.ended = false;
    }

    if (g.flying) {
        if (!g.decided) g.sim = Simulate(pos, vel, ball.GetAngularVelocity(), radius, maxSpeed);   // frozen once called
        float since = std::chrono::duration<float>(Clock::now() - g.touchAt).count();
        if (!g.decided && since >= kCallDelay) {
            g.callTarget = FindActiveTarget(gw);
            g.callHit = CallHit(g.callTarget, g.sim, radius);
            g.decided = true;
            g.decidedAt = Clock::now();
        }
        if (g.decided && std::chrono::duration<float>(Clock::now() - g.decidedAt).count() > kFlashSeconds) {
            g.flying = false;
            if (!g.ended && g.callTarget.found) {
                // End the shot: put the ball in the zone the map counts, stopped
                Vector dest;
                if (g.callHit) dest = g.callTarget.center;
                else {
                    Vector aim = g.sim.hitsBoard ? g.sim.boardPoint : pos;
                    dest = Vector(std::clamp(aim.X, -3700.f, 3700.f), kMissZoneY, std::clamp(aim.Z, 150.f, 1700.f));
                }
                ball.SetVelocity(Vector(0.f));
                ball.SetAngularVelocity(Vector(0.f), false);
                ball.SetLocation(dest);
                g.ended = true;
                if (g_onShot) g_onShot(g.callHit);
                g.awaitingMap = true;
                g.movedAt = Clock::now();
                pos = dest;                  // so our own move isn't taken for the map's reset next frame
            }
        }
        if (since > 4.f) g.flying = false;
    }

    g.lastPos = pos;
    g.haveLastPos = true;
    if (g.flying) DrawPrediction(canvas, gw);
}
