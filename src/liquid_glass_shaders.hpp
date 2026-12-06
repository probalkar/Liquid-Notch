#pragma once

inline constexpr const char* kLiquidGlassHLSL = R"HLSL(
struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}

// ============================================================================
// Separable 13-tap Gaussian Blur Pass
// ============================================================================
cbuffer BlurCB : register(b0) {
    float2 uBlurDir;
    float  uBlurScale;
    float  uPad0;
};

Texture2D    tBlurSrc : register(t0);
SamplerState sLinear  : register(s0);

float4 PSBlur(VSOut i) : SV_TARGET {
    static const float weights[7] = {
        0.19648255, 0.17466632, 0.12170275, 0.06598397,
        0.02799598, 0.00924472, 0.00237599
    };

    float4 acc = tBlurSrc.Sample(sLinear, i.uv) * weights[0];
    [unroll]
    for (int k = 1; k < 7; ++k) {
        float2 off = uBlurDir * (float(k) * uBlurScale);
        acc += tBlurSrc.Sample(sLinear, i.uv + off) * weights[k];
        acc += tBlurSrc.Sample(sLinear, i.uv - off) * weights[k];
    }
    return acc;
}

// ============================================================================
// Physically-Based Siri Liquid Glass + Single-Crest 3D Beat Ripple + Water Text
// ============================================================================
cbuffer GlassCB : register(b0) {
    float4 uCanvas;     // canvasW, canvasH, dpiScale, timeSec (physical px)
    float4 uCrop;       // winOffsetInCropX, winOffsetInCropY, cropW, cropH (physical px)
    float4 uNotch;      // cx, topY, halfWidth, height (physical px)
    float4 uShape;      // earR, botR, expandT, beatGlow (physical px)
    float4 uMorph;      // morphT (0..1), compactAlpha (0..1), waveIntensity (0..2), glassTransparency (0..1)
    float4 uRipples[6]; // originX, originY, age(0..1), strength
};

Texture2D tSharp   : register(t0);
Texture2D tBlur    : register(t1);
Texture2D tCompact : register(t2);

// Flush top-edge iPhone 13 notch SDF
float sdNotch(float2 p) {
    float px = abs(p.x - uNotch.x);
    float py = p.y - uNotch.y;
    float hw = uNotch.z;
    float H  = uNotch.w;
    float er = uShape.x;
    float br = uShape.y;

    float2 q = float2(px - (hw - br), py - (H - br));
    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - br;

    if (px > hw && py < er) {
        if (px < hw + er) {
            d = er - length(float2(px - (hw + er), py - er));
        } else {
            d = length(float2(px - (hw + er), max(py, 0.0)));
        }
    }
    return max(d, -py);
}

// Pure single-crest 3D Gaussian liquid ridge per bass beat
float evalRippleHeight(float2 p, float dpi, float expandT, float maxRad) {
    float h = 0.0;
    float packetW = lerp(8.5, 16.5, expandT) * dpi;
    float invW = 1.0 / packetW;
    float startRad = lerp(4.0, 23.0, expandT) * dpi;

    [unroll]
    for (int r = 0; r < 6; ++r) {
        float age = uRipples[r].z;
        float str = uRipples[r].w;
        if (age < 1.0 && str > 0.01) {
            float dist = length(p - uRipples[r].xy);
            float oneMinus = max(1.0 - age, 0.0001);
            float travel = 1.0 - pow(oneMinus, lerp(1.45, 1.24, expandT));
            float waveRad = startRad + travel * maxRad;
            float x = (dist - waveRad) * invW;
            float profile = exp(-x * x);
            float life = smoothstep(0.0, 0.04, age) * pow(oneMinus, lerp(1.35, 1.15, expandT));
            h += profile * life * str;
        }
    }
    return h;
}

float3 boostVibrancy(float3 col, float sat) {
    float luma = dot(col, float3(0.2126, 0.7152, 0.0722));
    return saturate(lerp(float3(luma, luma, luma), col, sat));
}

float4 PSGlass(VSOut inp) : SV_TARGET {
    float2 p          = inp.pos.xy;
    float  dpi        = max(uCanvas.z, 1.0);
    float  waveInt    = max(uMorph.z, 0.0);
    float  glassTrans = saturate(uMorph.w); // 0 = solid dark + edge glass hint, 1 = full Siri liquid glass
    float  d          = sdNotch(p);

    // 1. Soft ambient drop shadow outside the notch silhouette
    if (d > 1.25) {
        float shadowDist = d - 0.5;
        float shadowSpan = lerp(9.0, 22.0, uShape.z) * dpi;
        float shadowA = exp(-shadowDist / (shadowSpan * 0.36)) * lerp(0.26, 0.38, uShape.z);
        shadowA *= lerp(1.22, 1.00, glassTrans);
        float topFade = smoothstep(0.0, 6.0 * dpi, p.y - uNotch.y);
        return float4(0.0, 0.0, 0.0, shadowA * topFade);
    }

    float edgeAlpha = smoothstep(0.85, -0.85, d);
    float edgeDist  = max(-d, 0.0);

    // 2. Analytic SDF boundary normal
    float eps = 1.25;
    float2 grad = float2(
        sdNotch(p + float2(eps, 0.0)) - sdNotch(p - float2(eps, 0.0)),
        sdNotch(p + float2(0.0, eps)) - sdNotch(p - float2(0.0, eps))
    );
    float gLen = length(grad);
    float2 outDir = (gLen > 1e-4) ? (grad / gLen) : float2(0.0, 1.0);

    float vy = saturate((p.y - uNotch.y) / max(uNotch.w, 1.0));
    float topMask = smoothstep(0.0, 0.20, vy);

    // 3. Convex liquid-glass dome normal
    float bevelW = lerp(10.5, 32.0, uShape.z) * dpi;
    float u = saturate(edgeDist / bevelW);
    float rimCurve = pow(max(1.0 - u, 0.0001), 1.85);
    float lensSlope = rimCurve * lerp(1.35, 2.15, uShape.z) * topMask;

    float nxBody = ((p.x - uNotch.x) / max(uNotch.z, 1.0)) * 0.10 * vy;
    float nyBody = pow(max(vy, 0.0001), 2.2) * 0.14;
    float2 nXY = outDir * lensSlope + float2(nxBody, nyBody);

    // 4. Evaluate Single-Crest 3D Liquid Beat-Ripple Surface
    float topWaveClear = smoothstep(0.0, 2.0 * dpi, p.y - uNotch.y);
    float  hC           = 0.0;
    float2 waveTilt     = float2(0.0, 0.0);
    float  waveMask     = 0.0;
    float  causticFocus = 0.0;

    if (waveInt > 0.001) {
        float maxRad  = lerp(max(uNotch.z * 1.18, 56.0 * dpi), max(uNotch.z * 1.92, 180.0 * dpi), uShape.z);
        float packetW = lerp(8.5, 16.5, uShape.z) * dpi;
        float we      = 1.6 * dpi;

        hC        = evalRippleHeight(p, dpi, uShape.z, maxRad) * waveInt;
        float hXp = evalRippleHeight(p + float2(we, 0.0), dpi, uShape.z, maxRad) * waveInt;
        float hXm = evalRippleHeight(p - float2(we, 0.0), dpi, uShape.z, maxRad) * waveInt;
        float hYp = evalRippleHeight(p + float2(0.0, we), dpi, uShape.z, maxRad) * waveInt;
        float hYm = evalRippleHeight(p - float2(0.0, we), dpi, uShape.z, maxRad) * waveInt;

        float2 waveGrad = float2(hXp - hXm, hYp - hYm) / (2.0 * we);
        waveTilt = -waveGrad * (dpi * lerp(4.6, 6.8, uShape.z));
        float waveSlopeMag = length(waveTilt);
        waveMask = saturate(max(hC * 1.15, waveSlopeMag * 0.90)) * topWaveClear;

        // Scale-invariant Laplacian so crest caustics stay crisp across compact, expanded & solid modes
        float lapScale = (packetW * packetW) / max(we * we, 1.0);
        float waveLap  = (hXp + hXm + hYp + hYm - 4.0 * hC) * lapScale;
        causticFocus   = saturate(-waveLap * 0.22) * topWaveClear;
    }

    nXY += waveTilt * 1.35;
    float3 N = normalize(float3(nXY, 1.0));
    float3 N_wave = normalize(float3(waveTilt * 1.30, 1.0));
    float3 V = float3(0.0, 0.0, -1.0);

    // 5. Snell's Law Refraction with RGB Chromatic Dispersion
    float thickness = lerp(20.0, 58.0, uShape.z) * dpi;
    float dispBoost = 1.0 + waveMask * 0.45;
    float3 refrR = refract(V, N, 1.0 / (1.40 - 0.02 * dispBoost));
    float3 refrG = refract(V, N, 1.0 / 1.49);
    float3 refrB = refract(V, N, 1.0 / (1.59 + 0.03 * dispBoost));

    float2 offR = (refrR.xy / max(abs(refrR.z), 0.25)) * thickness;
    float2 offG = (refrG.xy / max(abs(refrG.z), 0.25)) * thickness;
    float2 offB = (refrB.xy / max(abs(refrB.z), 0.25)) * thickness;

    float2 baseCropPx = p + uCrop.xy;
    float2 invCrop    = 1.0 / max(uCrop.zw, float2(1.0, 1.0));

    float2 uvR = clamp((baseCropPx + offR) * invCrop, float2(0.002, 0.002), float2(0.998, 0.998));
    float2 uvG = clamp((baseCropPx + offG) * invCrop, float2(0.002, 0.002), float2(0.998, 0.998));
    float2 uvB = clamp((baseCropPx + offB) * invCrop, float2(0.002, 0.002), float2(0.998, 0.998));

    float3 sharpCol = float3(
        tSharp.Sample(sLinear, uvR).r,
        tSharp.Sample(sLinear, uvG).g,
        tSharp.Sample(sLinear, uvB).b
    );
    float3 blurCol = float3(
        tBlur.Sample(sLinear, uvR).r,
        tBlur.Sample(sLinear, uvG).g,
        tBlur.Sample(sLinear, uvB).b
    );

    float blurMix = smoothstep(0.10, 0.65, u) * lerp(0.45, 0.56, uShape.z) * (1.0 - 0.35 * smoothstep(0.65, 1.0, vy));
    blurMix *= (1.0 - waveMask * 0.55);
    float3 glassCol = lerp(sharpCol, blurCol, blurMix);
    glassCol = boostVibrancy(glassCol, 1.32) * 1.07 + float3(0.018, 0.022, 0.030);

    // 6. Optical Absorption:
    //    glassTrans = 1.0 -> full Siri liquid glass (dark top fading to clear glass bottom)
    //    glassTrans = 0.0 -> solid dark obsidian interior with a crisp hint of refracted glass at the outer edges
    float siriDark = smoothstep(0.82, 0.06, vy) * lerp(0.84, 0.78, uShape.z);
    siriDark *= lerp(0.62, 1.0, smoothstep(0.0, 0.35, u));

    float edgeGlassHint = (1.0 - smoothstep(0.0, 0.24, u)) * smoothstep(0.12, 0.88, vy);
    float solidDark = 0.985 - edgeGlassHint * 0.30;

    float darkFactor = lerp(solidDark, siriDark, glassTrans);
    float3 darkCore = float3(0.015, 0.018, 0.026);
    glassCol = lerp(glassCol, darkCore, darkFactor);

    // 7. Siri Iridescent Lower Caustic Band
    float horiz = saturate((p.x - (uNotch.x - uNotch.z)) / max(uNotch.z * 2.0, 1.0));
    float3 siriTint = lerp(
        float3(1.00, 0.44, 0.30),
        float3(0.46, 0.88, 1.00),
        smoothstep(0.15, 0.85, horiz)
    );
    float3 siriTint2 = lerp(siriTint, float3(0.76, 0.58, 1.00), smoothstep(0.65, 1.0, horiz) * 0.55);

    float scaledBeatGlow = uShape.w * min(waveInt, 1.5);
    float causticBand = exp(-pow((vy - 0.78) / 0.16, 2.0)) * (0.14 + 0.14 * scaledBeatGlow + 0.18 * rimCurve);
    float causticScale = lerp(0.18 * rimCurve, 1.0, glassTrans);
    glassCol += siriTint2 * causticBand * causticScale * (0.55 + 0.45 * uShape.z);

    // 8. Single-Key-Light 3D Liquid Wave Shading (visible in both solid-dark and transparent modes)
    float3 V_eye = float3(0.0, 0.0, 1.0);
    float3 L1 = normalize(float3(-0.45, -0.60, 0.66));
    float3 H1 = normalize(L1 + V_eye);

    float diffDelta = dot(N_wave, L1) - L1.z;
    float litSide = smoothstep(-0.08, 0.25, diffDelta);
    float troughShadow = saturate(-diffDelta * 2.1) * waveMask;
    float spec1 = pow(max(dot(N_wave, H1), 0.0001), 28.0) * litSide * waveMask;

    glassCol *= (1.0 - troughShadow * 0.46);
    glassCol += float3(0.95, 0.99, 1.00) * (spec1 * 0.72);
    glassCol += lerp(float3(0.60, 0.93, 1.00), siriTint2, 0.42) * (causticFocus * 0.42);
    glassCol += float3(0.84, 0.94, 1.00) * (saturate(hC) * 0.16 * topWaveClear);

    // 9. Compact Eyes / Song Title Floating Directly on the Rippling Water Surface
    if (uMorph.y > 0.001) {
        float2 invCanvas = 1.0 / max(uCanvas.xy, float2(1.0, 1.0));
        float morphMid = sin(saturate(uMorph.x) * 3.1415926);

        float2 waterOffPx = -waveTilt * (dpi * 7.8) + float2(0.0, hC * 2.3 * dpi);

        float2 uvTR = clamp((p + waterOffPx * 0.84) * invCanvas, float2(0.001, 0.001), float2(0.999, 0.999));
        float2 uvTG = clamp((p + waterOffPx)        * invCanvas, float2(0.001, 0.001), float2(0.999, 0.999));
        float2 uvTB = clamp((p + waterOffPx * 1.18) * invCanvas, float2(0.001, 0.001), float2(0.999, 0.999));

        float4 sR = tCompact.Sample(sLinear, uvTR);
        float4 sG = tCompact.Sample(sLinear, uvTG);
        float4 sB = tCompact.Sample(sLinear, uvTB);

        float3 textRGB = float3(sR.r, sG.g, sB.b);
        float  textA   = max(sG.a, max(sR.a, sB.a));

        float2 uvShad = clamp((p + waterOffPx - float2(0.0, 1.15 * dpi)) * invCanvas, float2(0.001, 0.001), float2(0.999, 0.999));
        float shadA = tCompact.Sample(sLinear, uvShad).a;

        if (morphMid > 0.005) {
            static const float2 kDirs[8] = {
                float2( 1.0,  0.0), float2(-1.0,  0.0),
                float2( 0.0,  1.0), float2( 0.0, -1.0),
                float2( 0.7071,  0.7071), float2(-0.7071,  0.7071),
                float2( 0.7071, -0.7071), float2(-0.7071, -0.7071)
            };
            float2 blurStep = (morphMid * 3.1 * dpi) * invCanvas;
            float4 acc = sG * 2.0;
            [unroll]
            for (int k = 0; k < 8; ++k) {
                acc += tCompact.Sample(sLinear, clamp(uvTG + kDirs[k] * blurStep, float2(0.001, 0.001), float2(0.999, 0.999)));
            }
            acc /= 10.0;

            float gooA = smoothstep(0.18, 0.54, acc.a);
            float gooEdge = exp(-pow((acc.a - 0.36) / 0.14, 2.0)) * morphMid;

            float blendM = morphMid * 0.88;
            textA   = lerp(textA, gooA, blendM);
            textRGB = lerp(textRGB, float3(0.96, 0.99, 1.00) * gooA, blendM);
            textRGB += lerp(float3(0.58, 0.92, 1.00), siriTint2, 0.4) * (gooEdge * 0.34);
            shadA   = lerp(shadA, gooA * 0.8, blendM);
        }

        textRGB *= (1.0 - troughShadow * 0.22);
        textRGB += (float3(0.95, 0.99, 1.00) * (spec1 * 0.42) + siriTint2 * (causticFocus * 0.26)) * textA;

        float ca = uMorph.y;
        glassCol *= (1.0 - shadA * 0.56 * ca);
        glassCol = glassCol * (1.0 - textA * ca) + textRGB * ca;
    }

    // 10. Grazing Fresnel Specular Glass Rim + Edge Catchlight
    float fresnel = pow(max(1.0 - saturate(N.z), 0.0001), 2.35) * topMask;
    float razorRim = smoothstep(3.2 * dpi, 0.0, edgeDist) * smoothstep(0.06, 0.35, vy);
    float bottomLight = smoothstep(0.42, 1.0, vy);
    float rimStrength = lerp(0.62, 1.00, glassTrans);

    float3 rimColor = lerp(float3(0.92, 0.97, 1.00), siriTint2, 0.28);
    glassCol += rimColor * (fresnel * (0.48 + 0.25 * bottomLight + 0.16 * waveMask) * rimStrength);
    glassCol += float3(1.00, 1.00, 1.00) * (razorRim * (0.28 + 0.42 * bottomLight + 0.18 * scaledBeatGlow + 0.22 * waveMask) * rimStrength);

    float innerShadow = smoothstep(0.0, 2.5 * dpi, edgeDist) * smoothstep(9.0 * dpi, 2.5 * dpi, edgeDist) * bottomLight;
    glassCol *= (1.0 - innerShadow * 0.14);

    glassCol = saturate(glassCol);
    return float4(glassCol * edgeAlpha, edgeAlpha);
}
)HLSL";