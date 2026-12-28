#pragma once
#include <fbxsdk.h>

namespace formaview::fbx_timing {
inline double playback_rate(FbxScene *scene) {
    auto &settings = scene->GetGlobalSettings();
    const auto mode = settings.GetTimeMode();
    return mode == FbxTime::eCustom ? settings.GetCustomFrameRate() : FbxTime::GetFrameRate(mode);
}
inline void set_playback_rate(FbxGlobalSettings &settings, double fps) {
    // Never quantize a source float (e.g. 23.976f) to a nearby NTSC rate.
    // TimeMode is shared by all takes, not a control for key density.
    const auto mode = FbxTime::ConvertFrameRateToTimeMode(fps);
    if (mode != FbxTime::eDefaultMode && mode != FbxTime::eCustom && FbxTime::GetFrameRate(mode) == fps) {
        settings.SetTimeMode(mode);
    } else {
        settings.SetTimeMode(FbxTime::eCustom);
        settings.SetCustomFrameRate(fps);
    }
}
} // namespace formaview::fbx_timing
