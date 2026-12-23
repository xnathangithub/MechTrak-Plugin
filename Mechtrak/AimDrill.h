#pragma once
#include "bakkesmod/plugin/bakkesmodplugin.h"

// Aim drill: the MechTrakAimDrill workshop map.
// In that map, every touch is predicted, called hit or miss on the spot, and the shot is ended
// right away so the map counts it and drops the next ball. Everything for the drill lives in
// AimDrill.cpp / AimDrill.h; the plugin records each shot in MechTrak::OnDrillShot.
namespace AimDrill {
    void Register(std::shared_ptr<CVarManagerWrapper> cvarManager, std::shared_ptr<GameWrapper> gameWrapper);
    // Per-frame work. Called from the plugin's existing drawable (a second RegisterDrawable never runs).
    void OnDraw(CanvasWrapper& canvas);
    // Called with hit/miss each time a shot is ended (the plugin records it if a drill session is running)
    void SetShotHandler(std::function<void(bool hit)> onShot);
}
