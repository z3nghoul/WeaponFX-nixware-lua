// Edge glow: a bright line along the silhouette of the model, drawn over the skin.
// The colour is written in HDR - well above 1.0 - so the game's own bloom picks it up and
// spreads it into a halo; the more intensity, the more bloom. The line is a fresnel edge:
// where the surface turns away from the eye, so it follows the contour and the folds.
// A soft band tints the edge (at most 1.0, never white); only a thin core on the silhouette gets
// the white and the HDR, so the bloom spreads a hot line outward instead of a wide white stripe,
// and a saturated bloom colour keeps the halo coloured.
// @overlay
// @colours
//   param0.x   thickness 0..1: how far in from the silhouette the glow reaches (default 0.1)
//   param0.y   softness 0..1: how wide the hot line on the silhouette is (default 0.3)
//   param0.z   HDR intensity 1..60: above 1 blooms, 4 to 12 is a strong halo (default 15.0)
//   param0.w   pulse 0..1: how much the glow breathes (default 0.0)
//   param1.xyz glow colour (default 1.0 1.0 1.0)
//   param1.w   white-hot core 0..1: a white-hot line on the silhouette, the halo round it keeps its colour, 0 = off (default 0.6)
//   param2.x   pixel edge 0..1: 0 = by the surface angle (round parts glow across), 1 a band of
//              fixed width in from the silhouette, the middle untouched (default 1)
//   param3.xyz bloom colour: the colour of the halo, white = the glow colour (default 1 1 1)
#include "weaponfx.hlsli"

// The hue of c at full brightness, purer by k: the brightest channel stays 1, the others fall.
// Above 1.0 every channel the game's tone mapping clips turns the colour towards white, so the
// brighter the glow, the purer its colour has to be to keep its hue.
float3 Pure(float3 c, float k) {
    c /= max(max(c.r, max(c.g, c.b)), 1e-3);
    return pow(saturate(c), k);
}

float4 main(PSIn i) : SV_Target {
    float thick  = saturate(g_fxParam[0].x);
    float soft   = saturate(g_fxParam[0].y);
    float hdr    = max(g_fxParam[0].z, 0.0);
    float pulse  = saturate(g_fxParam[0].w);
    float3 colA  = dot(g_fxParam[1].xyz, 1.0) > 0.0 ? g_fxParam[1].xyz : float3(1.0, 1.0, 1.0);
    float whiteCore = saturate(g_fxParam[1].w);   // 0 is off, not "the default"
    float pixelEdge = saturate(g_fxParam[2].x);   // 0 is the angle mode, not "the default"
    // A white (or unset) bloom colour means "the glow colour".
    bool ownBloom = dot(g_fxParam[3].xyz, 1.0) > 0.0 && min(g_fxParam[3].x, min(g_fxParam[3].y, g_fxParam[3].z)) < 0.995;

    // 1 facing the eye, 0 at the contour.
    float ndv = saturate(dot(Normal(i), -ViewDir(i)));
    float rim = 1.0 - ndv;

    // t: 0 where the glow starts, 1 at the silhouette. Thicker: it starts further in.
    // By the angle: where the surface turns away - on a round barrel a thick band reaches its middle.
    float edge = lerp(0.95, 0.5, thick);
    float tAngle = saturate((rim - edge) / (1.0 - edge));
    // In pixels: how far the silhouette is, from how fast the angle changes across the screen
    // (the angle reaches 0 there). A band of the same width all round, the middle left alone.
    float grad = length(float2(ddx(ndv), ddy(ndv)));
    float distPx = ndv / max(grad, 1e-5);
    float widthPx = lerp(1.5, 40.0, thick) * g_fxScreen.y / 1080.0;
    float tPixel = saturate(1.0 - distPx / widthPx);
    float t = saturate(lerp(tAngle, tPixel, pixelEdge));
    // The band: a soft tint of the glow colour over the skin, never above 1 and never white.
    float band = smoothstep(0.0, 1.0, t);
    // The core: squeezed onto the silhouette (softer = a little wider). Only it gets the white
    // and the HDR, so the game's bloom spreads a thin hot line outward, not a wide white stripe.
    float core = pow(t, lerp(14.0, 4.0, soft));
    // The white-hot part: a little wider than the core, so it is a visible line, not a sub-pixel one.
    float heat = whiteCore * pow(t, lerp(7.0, 2.5, soft));
    // What blooms: wider than the white core, so the game's bloom has enough area to make a halo.
    float emit = pow(t, lerp(4.0, 1.5, soft));

    float3 base = colA;
    float breath = 1.0 + pulse * 0.6 * sin(Time() * 3.0);
    // Added to the skin, so a little purer than picked: skin + glow must not wash out.
    float3 tint = Pure(base, 1.5) * band * 0.55;
    float3 hotLine = lerp(Pure(base, 1.5), float3(1.0, 1.0, 1.0), heat) * core;
    // The bloom: the part above 1.0, in the bloom colour. Only its hue counts (a dark pick still
    // blooms), and it gets purer as the intensity rises, so the halo keeps its colour.
    float3 bc = ownBloom ? g_fxParam[3].xyz : base;
    // On the white-hot line the HDR part turns white too - otherwise its colour, many times
    // brighter than the line, drowns the white; further out it keeps the bloom colour.
    float3 bloom = lerp(Pure(bc, max(hdr, 1.0)), float3(1.0, 1.0, 1.0), heat) * emit * max(hdr - 1.0, 0.0);
    float3 glow = (saturate(tint + hotLine) * min(hdr, 1.0) + bloom) * breath;

    // Alpha 0: added to what is under it, the skin stays.
    return float4(glow, 0.0);
}
