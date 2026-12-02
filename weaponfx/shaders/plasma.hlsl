// Molten energy flowing along the weapon's UV, with hot veins and a pulse.
//   param0.x  flow speed (default 1)
//   param0.y  vein scale 0.05..4 (default 1)
#include "weaponfx.hlsli"
#include "effects.hlsli"

float4 main(PSIn i) : SV_Target {
    float speed = g_fxParam[0].x;
    float scale = max(g_fxParam[0].y, 0.05);
    return float4(Plasma(i, speed, scale), 1.0);
}
