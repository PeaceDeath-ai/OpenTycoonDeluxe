// DirectX 12 Modern PBR, Edge-Directed Anti-Aliasing, Neon Emission & Dynamic Weather for OpenTTD
// High-fidelity isometric shading: Anti-Pixelated Edge Smoothing, Pseudo-PBR Normals (Sobel filter),
// Water Specular & Fresnel, Screen-Space Ambient Occlusion (SSAO), Neon Emission Bloom and Dynamic Weather.

cbuffer WeatherConstants : register(b0)
{
    float c_time;              // Continuous game time in seconds
    float c_time_of_day;       // Fixed to clear daylight
    float c_weather_type;      // 0=Clear, 1=Rain, 2=Thunderstorm, 3=Snow, 4=Fog
    float c_weather_intensity; // 0.0 to 1.0 (smooth blend)
    float c_wind_speed;        // Wind speed & direction
    float c_lightning_flash;   // Subtle cloud flash intensity
    float2 c_screen_size;      // Resolution (width, height)
    uint  c_hdr_mode;          // 1=scRGB HDR, 0=SDR
    uint  c_is_8bpp;           // 1=8bpp Paletted, 0=32bpp RGBA
    float c_hdr_peak_nits;     // e.g. 1000.0f
    float c_bloom_intensity;   // Subtle bloom for lights
    float c_cloud_density;     // 0.0 to 1.0
    float c_fog_density;       // 0.0 to 1.0
    float2 c_camera_offset;    // Viewport pan offset for parallax
    float c_season_autumn;     // 0.0 to 1.0 (Autumn foliage shift)
    float c_season_snow;       // 0.0 to 1.0 (Winter snow layering)
    float c_heat_haze_intensity; // Heat distortion strength
    float c_unused_pad;
};

Texture2D<float4> g_texGame : register(t0);
Texture2D<float4> g_texPalette : register(t1);
Texture2D<uint>   g_texGame8bpp : register(t2);

SamplerState g_samplerPoint : register(s0);
SamplerState g_samplerLinear : register(s1);

struct VSOutput
{
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOutput VSMain(uint vertexId : SV_VertexID)
{
    VSOutput output;
    float2 uv = float2((vertexId << 1) & 2, vertexId & 2);
    output.uv = uv;
    output.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return output;
}

float Hash21(float2 p)
{
    p = frac(p * float2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return frac(p.x * p.y);
}

float Noise2D(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    f = f * f * (3.0f - 2.0f * f);

    float a = Hash21(i);
    float b = Hash21(i + float2(1.0f, 0.0f));
    float c = Hash21(i + float2(0.0f, 1.0f));
    float d = Hash21(i + float2(1.0f, 1.0f));

    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float FBM(float2 p)
{
    float v = 0.0f;
    float a = 0.5f;
    float2 shift = float2(100.0f, 100.0f);
    for (int i = 0; i < 4; ++i)
    {
        v += a * Noise2D(p);
        p = p * 2.05f + shift;
        a *= 0.5f;
    }
    return v;
}

float4 SampleGameRaw(float2 uv)
{
    int3 texCoord = int3((int)(uv.x * c_screen_size.x), (int)(uv.y * c_screen_size.y), 0);
    if (c_is_8bpp != 0)
    {
        uint palIndex = g_texGame8bpp.Load(texCoord);
        return g_texPalette.Load(int3(palIndex, 0, 0));
    }
    else
    {
        return g_texGame.Load(texCoord);
    }
}

float3 SampleGameColor(float2 uv)
{
    return SampleGameRaw(uv).rgb;
}

float SampleLuminance(float2 uv)
{
    float3 col = SampleGameColor(uv);
    return dot(col, float3(0.299f, 0.587f, 0.114f));
}

// Local elevation proxy: how much brighter a pixel is than the ground directly below it
// (in screen space +y points toward the viewer, so "below" is where the ground under an
// object sits). Flat terrain yields ~0 regardless of its absolute brightness, which kills
// false shadows on plain textures. Only true silhouette objects rise above zero.
float ComputeHeightProxy(float2 uv, float2 texel)
{
    float centerLum = SampleLuminance(uv);
    float groundLum = min(SampleLuminance(uv + float2( 0.0f, 4.0f) * texel),
                     min(SampleLuminance(uv + float2(-2.0f, 8.0f) * texel),
                         SampleLuminance(uv + float2( 2.0f, 8.0f) * texel)));
    return saturate(centerLum - groundLum);
}

// Screen-space directional shadow marching driven by the local elevation proxy.
// A pixel is darkened only when an occluder toward the sun genuinely stands above the
// ground AND above the receiver. March length is capped so shadows never smear across
// half the screen.
float ComputeDirectionalShadow(float2 uv, float2 lightDir, float2 texel)
{
    float centerH = ComputeHeightProxy(uv, texel);
    float shadow = 1.0f;

    const int kSteps = 5;
    float stepLen = 1.5f;
    for (int i = 0; i < kSteps; ++i)
    {
        float2 sampleUV = uv + lightDir * texel * stepLen;
        float occluderH = ComputeHeightProxy(sampleUV, texel);

        // Occluder must be a real elevated silhouette and higher than the receiver.
        float elevation = occluderH - centerH;
        if (occluderH > 0.04f && elevation > 0.05f)
        {
            float distFade = 1.0f - (float)i / (float)kSteps;
            float occl = saturate(elevation * 3.0f) * distFade;
            shadow = min(shadow, 1.0f - occl * 0.55f);
        }
        stepLen *= 1.9f;
    }
    return shadow;
}

// Edge-Directed Anti-Aliasing (EDAA) for High-Res 32bpp Pixel-Art Smoothing
float3 SmoothPixelJaggies(float2 uv, float3 centerCol, float2 texel)
{
    float3 colN  = SampleGameColor(uv + float2(0.0f, -texel.y));
    float3 colS  = SampleGameColor(uv + float2(0.0f,  texel.y));
    float3 colW  = SampleGameColor(uv + float2(-texel.x, 0.0f));
    float3 colE  = SampleGameColor(uv + float2( texel.x, 0.0f));
    float3 colNW = SampleGameColor(uv + float2(-texel.x, -texel.y));
    float3 colNE = SampleGameColor(uv + float2( texel.x, -texel.y));
    float3 colSW = SampleGameColor(uv + float2(-texel.x,  texel.y));
    float3 colSE = SampleGameColor(uv + float2( texel.x,  texel.y));

    float lumM  = dot(centerCol, float3(0.299f, 0.587f, 0.114f));
    float lumN  = dot(colN,  float3(0.299f, 0.587f, 0.114f));
    float lumS  = dot(colS,  float3(0.299f, 0.587f, 0.114f));
    float lumW  = dot(colW,  float3(0.299f, 0.587f, 0.114f));
    float lumE  = dot(colE,  float3(0.299f, 0.587f, 0.114f));
    float lumNW = dot(colNW, float3(0.299f, 0.587f, 0.114f));
    float lumNE = dot(colNE, float3(0.299f, 0.587f, 0.114f));
    float lumSW = dot(colSW, float3(0.299f, 0.587f, 0.114f));
    float lumSE = dot(colSE, float3(0.299f, 0.587f, 0.114f));

    float edgeH = abs((lumNW + 2.0f * lumN + lumNE) - (lumSW + 2.0f * lumS + lumSE));
    float edgeV = abs((lumNW + 2.0f * lumW + lumSW) - (lumNE + 2.0f * lumE + lumSE));
    float edgeStrength = saturate(edgeH + edgeV);

    float edgeD1 = abs(dot(colNW, float3(0.33f, 0.33f, 0.33f)) - dot(colSE, float3(0.33f, 0.33f, 0.33f)));
    float edgeD2 = abs(dot(colNE, float3(0.33f, 0.33f, 0.33f)) - dot(colSW, float3(0.33f, 0.33f, 0.33f)));

    float3 blendDiag = (edgeD1 < edgeD2) ? (colNW + colSE) * 0.5f : (colNE + colSW) * 0.5f;
    float3 blendCross = (colN + colS + colW + colE) * 0.25f;

    float3 smoothed = lerp(centerCol, lerp(blendCross, blendDiag, 0.55f), edgeStrength * 0.45f);

    float sharpness = 0.25f;
    float peak = -1.0f / (sharpness * 4.0f + 1.0f);
    float3 sharpCol = (colN + colS + colW + colE) * (-peak) + smoothed * (1.0f + 4.0f * peak);

    return clamp(sharpCol, min(centerCol, min(min(colN, colS), min(colW, colE))),
                           max(centerCol, max(max(colN, colS), max(colW, colE))));
}

// Downward falling rain streaks
float DownwardRain(float2 uv, float scale, float speed)
{
    float2 p = uv;
    p.x += p.y * 0.20f;
    p *= scale;
    p.y -= c_time * speed;
    p.x -= c_time * (speed * 0.10f * c_wind_speed);

    float2 cell = floor(p);
    float2 f = frac(p);

    float h = Hash21(cell);
    if (h > 0.16f) return 0.0f;

    float lineDist = abs(f.x - (h * 0.6f + 0.2f));
    float streak = smoothstep(0.035f, 0.003f, lineDist);
    streak *= smoothstep(0.0f, 0.35f, f.y) * smoothstep(1.0f, 0.65f, f.y);

    return streak * (0.25f + 0.75f * h);
}

// Gentle snowflakes drifting downwards
float DownwardSnow(float2 uv, float scale, float speed)
{
    float2 p = uv * scale;
    p.y -= c_time * speed;
    p.x += sin(c_time * 0.75f + p.y * 0.35f) * 0.30f - c_time * (c_wind_speed * 0.08f);

    float2 cell = floor(p);
    float2 f = frac(p) - 0.5f;

    float h = Hash21(cell);
    if (h > 0.10f) return 0.0f;

    float2 offset = float2(sin(c_time * 1.1f + h * 6.28f), cos(c_time * 1.0f + h * 6.28f)) * 0.15f;
    float dist = length(f - offset);
    float flake = smoothstep(0.16f, 0.02f, dist);

    return flake * (0.4f + 0.6f * h);
}

// Neon Emission: detect windows, headlights, and railway signals
float3 CalculateNeonEmission(float2 uv, float3 baseColor, float2 texel)
{
    // Window yellow/orange light, red/green signal lights
    bool isWarmLight = (baseColor.r > 0.85f && baseColor.g > 0.65f && baseColor.b < 0.35f);
    bool isTrafficRed = (baseColor.r > 0.80f && baseColor.g < 0.20f && baseColor.b < 0.20f);
    bool isTrafficGreen = (baseColor.g > 0.80f && baseColor.r < 0.25f && baseColor.b < 0.35f);

    float3 emissiveGlow = float3(0.0f, 0.0f, 0.0f);
    if (isWarmLight || isTrafficRed || isTrafficGreen)
    {
        // 4-tap cross bloom blur for soft neon halo
        float3 glowTap = float3(0.0f, 0.0f, 0.0f);
        glowTap += SampleGameColor(uv + float2(-texel.x * 2.0f, 0.0f));
        glowTap += SampleGameColor(uv + float2( texel.x * 2.0f, 0.0f));
        glowTap += SampleGameColor(uv + float2(0.0f, -texel.y * 2.0f));
        glowTap += SampleGameColor(uv + float2(0.0f,  texel.y * 2.0f));
        glowTap *= 0.25f;

        emissiveGlow = baseColor * 0.40f + glowTap * 0.20f;
    }
    return emissiveGlow;
}

float4 PSMain(VSOutput input) : SV_TARGET
{
    float2 uv = input.uv;
    float2 texel = 1.0f / c_screen_size;

    // Optical Heat Haze Distortion over locomotive smoke & industrial chimneys
    if (c_heat_haze_intensity > 0.01f)
    {
        float hazeMask = 0.0f;
        [unroll]
        for (int step = 1; step <= 5; ++step)
        {
            float2 checkUV = uv + float2(0.0f, texel.y * (float)step * 6.0f);
            float3 c = SampleGameColor(checkUV);
            float d1 = abs(c.r - c.g);
            float d2 = abs(c.g - c.b);
            if (d1 < 0.05f && d2 < 0.05f && c.r > 0.58f && c.r < 0.96f)
            {
                hazeMask = max(hazeMask, 1.0f - (float)step * 0.18f);
            }
        }
        if (hazeMask > 0.02f)
        {
            float2 hazeWarp = float2(
                sin(uv.y * 220.0f + c_time * 12.0f),
                cos(uv.x * 180.0f + c_time * 9.0f)
            ) * (texel * 2.8f * hazeMask * c_heat_haze_intensity);
            uv += hazeWarp;
        }
    }

    // 1. Base Game Pixel with Edge-Directed Anti-Aliasing (EDAA) + RCAS Sharpener
    float3 rawColor = SampleGameColor(uv);
    float3 baseColor = SmoothPixelJaggies(uv, rawColor, texel);

    // 2. Pseudo-PBR: Surface Normal Reconstruction via Sobel filter
    float lumTL = SampleLuminance(uv + float2(-texel.x, -texel.y));
    float lumT  = SampleLuminance(uv + float2(0.0f,     -texel.y));
    float lumTR = SampleLuminance(uv + float2( texel.x, -texel.y));
    float lumL  = SampleLuminance(uv + float2(-texel.x,  0.0f));
    float lumR  = SampleLuminance(uv + float2( texel.x,  0.0f));
    float lumBL = SampleLuminance(uv + float2(-texel.x,  texel.y));
    float lumB  = SampleLuminance(uv + float2(0.0f,      texel.y));
    float lumBR = SampleLuminance(uv + float2( texel.x,  texel.y));

    float dX = (lumTR + 2.0f * lumR + lumBR) - (lumTL + 2.0f * lumL + lumBL);
    float dY = (lumBL + 2.0f * lumB + lumBR) - (lumTL + 2.0f * lumT + lumTR);

    // Reconstructed world normal (angled isometric perspective)
    float normalStrength = 1.6f;
    float3 N = normalize(float3(-dX * normalStrength, -dY * normalStrength, 1.0f));

    // Directional Sun Light (coming from top-right in isometric projection)
    float3 L = normalize(float3(0.55f, -0.65f, 0.75f));
    float3 V = float3(0.0f, 0.0f, 1.0f);
    float3 H = normalize(L + V);

    float NdotL = max(dot(N, L), 0.0f);
    float diffuseShading = 0.82f + 0.18f * NdotL;

    // 3. Screen-Space Ambient Occlusion (8-tap micro-shadowing in crevices)
    float centerLum = dot(baseColor, float3(0.299f, 0.587f, 0.114f));
    float occ = 0.0f;
    float2 aoOffsets[8] = {
        float2(-1.5f, -1.5f), float2(0.0f, -2.0f), float2(1.5f, -1.5f), float2(-2.0f, 0.0f),
        float2( 2.0f,  0.0f), float2(-1.5f, 1.5f), float2(0.0f,  2.0f), float2( 1.5f,  1.5f)
    };
    [unroll]
    for (int k = 0; k < 8; ++k)
    {
        float tapLum = SampleLuminance(uv + aoOffsets[k] * texel);
        occ += max(0.0f, tapLum - centerLum);
    }
    float aoFactor = saturate(1.0f - occ * 0.14f);

    // Apply diffuse normal modulation and AO
    float3 litColor = baseColor * diffuseShading * aoFactor;

    // 3b. Screen-space directional shadows (trees / terrain steps / buildings cast onto ground)
    float2 lightDir2D = normalize(float2(L.x, -L.y));
    float dirShadow = ComputeDirectionalShadow(uv, lightDir2D, texel);
    litColor *= lerp(0.62f, 1.0f, dirShadow);

    // 4. Neon Emission Bloom for windows and signals
    float3 emission = CalculateNeonEmission(uv, baseColor, texel);
    litColor += emission;

    // 5. Water detection & Specular / Fresnel highlights
    bool isWater = (baseColor.b > baseColor.r * 1.35f) && (baseColor.b > baseColor.g * 0.95f) && (baseColor.b > 0.20f);
    if (isWater)
    {
        float2 waveUV = uv * float2(120.0f, 80.0f) + float2(c_time * 0.35f, c_time * 0.20f);
        float wave = sin(waveUV.x + waveUV.y) * cos(waveUV.x * 0.7f - waveUV.y * 1.1f);
        float3 waterNormal = normalize(N + float3(wave * 0.12f, wave * 0.10f, 0.0f));

        float3 waterH = normalize(L + V);
        float NdotH = max(dot(waterNormal, waterH), 0.0f);
        float specular = pow(NdotH, 48.0f);

        float fresnel = pow(1.0f - max(dot(waterNormal, V), 0.0f), 3.0f);
        float3 skyReflectColor = float3(0.70f, 0.85f, 1.0f);

        litColor = lerp(litColor, skyReflectColor, fresnel * 0.30f);
        litColor += float3(1.0f, 0.98f, 0.90f) * (specular * 0.45f);
    }

    // 5.5 Seasonal Foliage & Snow Layering
    if (c_season_autumn > 0.01f)
    {
        bool isGreen = (baseColor.g > baseColor.r + 0.035f && baseColor.g > baseColor.b + 0.035f);
        if (isGreen)
        {
            bool isCanopy = (baseColor.g < 0.44f && baseColor.r > 0.10f);
            if (isCanopy)
            {
                float leafNoise = frac(sin(dot(floor(uv * c_screen_size * 0.08f), float2(12.9898f, 78.233f))) * 43758.5453f);
                float3 autumnColor = lerp(float3(0.86f, 0.62f, 0.14f), float3(0.78f, 0.28f, 0.12f), leafNoise);
                float canopyLum = dot(baseColor, float3(0.299f, 0.587f, 0.114f));
                float3 autumnFoliage = autumnColor * (canopyLum * 2.2f);
                litColor = lerp(litColor, autumnFoliage, c_season_autumn * 0.88f);
            }
            else
            {
                float3 deadLawn = baseColor * 0.70f + float3(0.48f, 0.44f, 0.22f) * 0.30f;
                litColor = lerp(litColor, deadLawn, c_season_autumn * 0.60f);
            }
        }
    }

    if (c_season_snow > 0.01f)
    {
        // Snow accumulation on flat tops (roofs, terraces, mountain plateaus)
        float isFlatTop = smoothstep(0.75f, 0.94f, N.z);
        float isSnowSurface = isFlatTop * (1.0f - isWater);
        float3 snowShade = float3(0.92f, 0.95f, 1.0f);
        litColor = lerp(litColor, snowShade * (0.85f + 0.15f * NdotL), isSnowSurface * c_season_snow * 0.78f);

        if (isWater > 0.5f)
        {
            float3 iceColor = float3(0.60f, 0.74f, 0.84f);
            litColor = lerp(litColor, iceColor, c_season_snow * 0.70f);
        }
    }

    // 6. Gentle Floating Cloud Shadows
    float2 cloudUV = uv * float2(2.0f, 1.2f) + float2(c_time * 0.005f + c_wind_speed * 0.003f, c_time * 0.002f);
    float cloudNoise = FBM(cloudUV);
    float cloudShadow = smoothstep(0.50f, 0.75f, cloudNoise) * c_cloud_density * 0.18f;
    float3 cloudMult = lerp(1.0f, float3(0.88f, 0.90f, 0.94f), cloudShadow);
    litColor *= cloudMult;

    // 7. Subtle Dynamic Weather
    float weatherType = c_weather_type;
    float weatherIntensity = c_weather_intensity;

    if (weatherType == 1.0f || weatherType == 2.0f)
    {
        litColor *= lerp(1.0f, 0.90f, weatherIntensity);

        float rain = 0.0f;
        rain += DownwardRain(uv, 140.0f, 3.8f) * 0.50f;
        rain += DownwardRain(uv + 0.31f, 210.0f, 4.8f) * 0.32f;
        rain += DownwardRain(uv + 0.69f, 310.0f, 6.0f) * 0.18f;

        float3 rainColor = float3(0.85f, 0.90f, 0.98f);
        litColor += rain * rainColor * weatherIntensity * 0.35f;

        if (weatherType == 2.0f && c_lightning_flash > 0.01f)
        {
            litColor += float3(0.12f, 0.14f, 0.20f) * c_lightning_flash;
        }
    }
    else if (weatherType == 3.0f)
    {
        float snow = 0.0f;
        snow += DownwardSnow(uv, 80.0f, 0.70f) * 0.55f;
        snow += DownwardSnow(uv + 0.37f, 130.0f, 1.05f) * 0.35f;
        snow += DownwardSnow(uv + 0.73f, 190.0f, 1.45f) * 0.20f;

        litColor += float3(0.96f, 0.98f, 1.0f) * (snow * weatherIntensity * 0.55f);
    }
    else if (weatherType == 4.0f)
    {
        float fog = FBM(uv * float2(2.5f, 1.2f) + float2(c_time * 0.003f, 0.0f));
        float3 fogColor = float3(0.78f, 0.82f, 0.88f);
        litColor = lerp(litColor, fogColor, fog * c_fog_density * 0.25f);
    }

    // 8. Final Output
    if (c_hdr_mode != 0)
    {
        return float4(litColor, 1.0f);
    }
    else
    {
        return float4(saturate(litColor), 1.0f);
    }
}
