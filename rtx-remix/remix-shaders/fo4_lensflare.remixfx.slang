//! remixfx effect.id      = fo4_lensflare
//! remixfx effect.name    = Fallout 4 Lens Flares
//! remixfx effect.domain  = display
//! remixfx effect.enabled = false
//! remixfx param.strength = float 4 [0..8] step 0.01
//! remixfx param.strength.tooltip = Brightness of the game's lens flares. 0 turns them off.
//! remixfx param.size = float 0.35 [0.01..2] step 0.01
//! remixfx param.size.tooltip = Screen heights per unit of a LENS sprite size (fitted to the game.s explosion flares at about 0.35).
//! remixfx param.occlusionMargin = float 0.05 [0..1] step 0.01
//! remixfx param.occlusionMargin.tooltip = How far in front of a light, as a fraction of its distance, a surface must be to hide its flare (explosions sit on the ground they light).
//! remixfx param.category = Flares (set by the plugin)
//! remixfx param.light0 = float4 0 0 0 0 [-100000..100000]
//! remixfx param.light0.gameValue = __fo4.lens.light0
//! remixfx param.light1 = float4 0 0 0 0 [-100000..100000]
//! remixfx param.light1.gameValue = __fo4.lens.light1
//! remixfx param.light2 = float4 0 0 0 0 [-100000..100000]
//! remixfx param.light2.gameValue = __fo4.lens.light2
//! remixfx param.light3 = float4 0 0 0 0 [-100000..100000]
//! remixfx param.light3.gameValue = __fo4.lens.light3
//! remixfx param.count = float 0 [0..32] step 1
//! remixfx param.count.gameValue = __fo4.lens.count
//! remixfx param.sa0 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa0.gameValue = __fo4.lens.sa0
//! remixfx param.sb0 = float4 0 0 0 0 [0..64]
//! remixfx param.sb0.gameValue = __fo4.lens.sb0
//! remixfx param.sa1 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa1.gameValue = __fo4.lens.sa1
//! remixfx param.sb1 = float4 0 0 0 0 [0..64]
//! remixfx param.sb1.gameValue = __fo4.lens.sb1
//! remixfx param.sa2 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa2.gameValue = __fo4.lens.sa2
//! remixfx param.sb2 = float4 0 0 0 0 [0..64]
//! remixfx param.sb2.gameValue = __fo4.lens.sb2
//! remixfx param.sa3 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa3.gameValue = __fo4.lens.sa3
//! remixfx param.sb3 = float4 0 0 0 0 [0..64]
//! remixfx param.sb3.gameValue = __fo4.lens.sb3
//! remixfx param.sa4 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa4.gameValue = __fo4.lens.sa4
//! remixfx param.sb4 = float4 0 0 0 0 [0..64]
//! remixfx param.sb4.gameValue = __fo4.lens.sb4
//! remixfx param.sa5 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa5.gameValue = __fo4.lens.sa5
//! remixfx param.sb5 = float4 0 0 0 0 [0..64]
//! remixfx param.sb5.gameValue = __fo4.lens.sb5
//! remixfx param.sa6 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa6.gameValue = __fo4.lens.sa6
//! remixfx param.sb6 = float4 0 0 0 0 [0..64]
//! remixfx param.sb6.gameValue = __fo4.lens.sb6
//! remixfx param.sa7 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa7.gameValue = __fo4.lens.sa7
//! remixfx param.sb7 = float4 0 0 0 0 [0..64]
//! remixfx param.sb7.gameValue = __fo4.lens.sb7
//! remixfx param.sa8 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa8.gameValue = __fo4.lens.sa8
//! remixfx param.sb8 = float4 0 0 0 0 [0..64]
//! remixfx param.sb8.gameValue = __fo4.lens.sb8
//! remixfx param.sa9 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa9.gameValue = __fo4.lens.sa9
//! remixfx param.sb9 = float4 0 0 0 0 [0..64]
//! remixfx param.sb9.gameValue = __fo4.lens.sb9
//! remixfx param.sa10 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa10.gameValue = __fo4.lens.sa10
//! remixfx param.sb10 = float4 0 0 0 0 [0..64]
//! remixfx param.sb10.gameValue = __fo4.lens.sb10
//! remixfx param.sa11 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa11.gameValue = __fo4.lens.sa11
//! remixfx param.sb11 = float4 0 0 0 0 [0..64]
//! remixfx param.sb11.gameValue = __fo4.lens.sb11
//! remixfx param.sa12 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa12.gameValue = __fo4.lens.sa12
//! remixfx param.sb12 = float4 0 0 0 0 [0..64]
//! remixfx param.sb12.gameValue = __fo4.lens.sb12
//! remixfx param.sa13 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa13.gameValue = __fo4.lens.sa13
//! remixfx param.sb13 = float4 0 0 0 0 [0..64]
//! remixfx param.sb13.gameValue = __fo4.lens.sb13
//! remixfx param.sa14 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa14.gameValue = __fo4.lens.sa14
//! remixfx param.sb14 = float4 0 0 0 0 [0..64]
//! remixfx param.sb14.gameValue = __fo4.lens.sb14
//! remixfx param.sa15 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa15.gameValue = __fo4.lens.sa15
//! remixfx param.sb15 = float4 0 0 0 0 [0..64]
//! remixfx param.sb15.gameValue = __fo4.lens.sb15
//! remixfx param.sa16 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa16.gameValue = __fo4.lens.sa16
//! remixfx param.sb16 = float4 0 0 0 0 [0..64]
//! remixfx param.sb16.gameValue = __fo4.lens.sb16
//! remixfx param.sa17 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa17.gameValue = __fo4.lens.sa17
//! remixfx param.sb17 = float4 0 0 0 0 [0..64]
//! remixfx param.sb17.gameValue = __fo4.lens.sb17
//! remixfx param.sa18 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa18.gameValue = __fo4.lens.sa18
//! remixfx param.sb18 = float4 0 0 0 0 [0..64]
//! remixfx param.sb18.gameValue = __fo4.lens.sb18
//! remixfx param.sa19 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa19.gameValue = __fo4.lens.sa19
//! remixfx param.sb19 = float4 0 0 0 0 [0..64]
//! remixfx param.sb19.gameValue = __fo4.lens.sb19
//! remixfx param.sa20 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa20.gameValue = __fo4.lens.sa20
//! remixfx param.sb20 = float4 0 0 0 0 [0..64]
//! remixfx param.sb20.gameValue = __fo4.lens.sb20
//! remixfx param.sa21 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa21.gameValue = __fo4.lens.sa21
//! remixfx param.sb21 = float4 0 0 0 0 [0..64]
//! remixfx param.sb21.gameValue = __fo4.lens.sb21
//! remixfx param.sa22 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa22.gameValue = __fo4.lens.sa22
//! remixfx param.sb22 = float4 0 0 0 0 [0..64]
//! remixfx param.sb22.gameValue = __fo4.lens.sb22
//! remixfx param.sa23 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa23.gameValue = __fo4.lens.sa23
//! remixfx param.sb23 = float4 0 0 0 0 [0..64]
//! remixfx param.sb23.gameValue = __fo4.lens.sb23
//! remixfx param.sa24 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa24.gameValue = __fo4.lens.sa24
//! remixfx param.sb24 = float4 0 0 0 0 [0..64]
//! remixfx param.sb24.gameValue = __fo4.lens.sb24
//! remixfx param.sa25 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa25.gameValue = __fo4.lens.sa25
//! remixfx param.sb25 = float4 0 0 0 0 [0..64]
//! remixfx param.sb25.gameValue = __fo4.lens.sb25
//! remixfx param.sa26 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa26.gameValue = __fo4.lens.sa26
//! remixfx param.sb26 = float4 0 0 0 0 [0..64]
//! remixfx param.sb26.gameValue = __fo4.lens.sb26
//! remixfx param.sa27 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa27.gameValue = __fo4.lens.sa27
//! remixfx param.sb27 = float4 0 0 0 0 [0..64]
//! remixfx param.sb27.gameValue = __fo4.lens.sb27
//! remixfx param.sa28 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa28.gameValue = __fo4.lens.sa28
//! remixfx param.sb28 = float4 0 0 0 0 [0..64]
//! remixfx param.sb28.gameValue = __fo4.lens.sb28
//! remixfx param.sa29 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa29.gameValue = __fo4.lens.sa29
//! remixfx param.sb29 = float4 0 0 0 0 [0..64]
//! remixfx param.sb29.gameValue = __fo4.lens.sb29
//! remixfx param.sa30 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa30.gameValue = __fo4.lens.sa30
//! remixfx param.sb30 = float4 0 0 0 0 [0..64]
//! remixfx param.sb30.gameValue = __fo4.lens.sb30
//! remixfx param.sa31 = float4 0 0 0 0 [-64..256]
//! remixfx param.sa31.gameValue = __fo4.lens.sa31
//! remixfx param.sb31 = float4 0 0 0 0 [0..64]
//! remixfx param.sb31.gameValue = __fo4.lens.sb31
//! remixfx texture.LensSoftReflectionRound01.file = fo4_lensflare/LensSoftReflectionRound01_d.dds
//! remixfx texture.LensSoftReflectionRound01.srgb = true
//! remixfx texture.LensHexShape01.file = fo4_lensflare/LensHexShape01_d.dds
//! remixfx texture.LensHexShape01.srgb = true
//! remixfx texture.LensHexShape02.file = fo4_lensflare/LensHexShape02_d.dds
//! remixfx texture.LensHexShape02.srgb = true
//! remixfx texture.GeneralGlow01.file = fo4_lensflare/GeneralGlow01_d.dds
//! remixfx texture.GeneralGlow01.srgb = true
//! remixfx texture.FireGlow.file = fo4_lensflare/FireGlow_d.dds
//! remixfx texture.FireGlow.srgb = true
//! remixfx texture.GlowCircle01.file = fo4_lensflare/GlowCircle01_d.dds
//! remixfx texture.GlowCircle01.srgb = true
//! remixfx texture.LensStreakSmudge.file = fo4_lensflare/LensStreakSmudge_d.dds
//! remixfx texture.LensStreakSmudge.srgb = true
//! remixfx texture.LensGlow01.file = fo4_lensflare/LensGlow01_d.dds
//! remixfx texture.LensGlow01.srgb = true
//! remixfx texture.LensFlareRays01.file = fo4_lensflare/LensFlareRays01_d.dds
//! remixfx texture.LensFlareRays01.srgb = true
//! remixfx texture.LensFlareCenter.file = fo4_lensflare/LensFlareCenter_d.dds
//! remixfx texture.LensFlareCenter.srgb = true
//! remixfx texture.SpikeFlare01.file = fo4_lensflare/SpikeFlare01_d.dds
//! remixfx texture.SpikeFlare01.srgb = true
//! remixfx pass.main = entry main over output read LensSoftReflectionRound01 read LensHexShape01 read LensHexShape02 read GeneralGlow01 read FireGlow read GlowCircle01 read LensStreakSmudge read LensGlow01 read LensFlareRays01 read LensFlareCenter read SpikeFlare01 write output

// The game's lens flares (LENS records). FO4RemixPlugin finds the lights in view that carry one and sends up to
// four sources (lightN: screen u, v, intensity, view distance in scene units) and up to 32 sprites (saN: position
// along the light-to-centre axis, width, height in screen heights, texture slot + 16 x source; sbN: colour times
// opacity, flags). The sprite textures are the game's own, which the plugin writes into fo4_lensflare/ next to this
// file from the game's archives at start. The scene in front of a source hides it (a 3x3 depth test around it).
// Generated by tools/gen_lensflare_effect.py.

#include "remixfx_bindings.slangh"

static const uint kStrength = 0u;
static const uint kSize = 1u;
static const uint kOcclusionMargin = 2u;
static const uint kLight0 = 3u;
static const uint kCount = 19u;
static const uint kSprite0 = 20u;

REMIXFX_READ(REMIXFX_TEX_LensSoftReflectionRound01) Sampler2D<float4> Tex0;
REMIXFX_READ(REMIXFX_TEX_LensHexShape01) Sampler2D<float4> Tex1;
REMIXFX_READ(REMIXFX_TEX_LensHexShape02) Sampler2D<float4> Tex2;
REMIXFX_READ(REMIXFX_TEX_GeneralGlow01) Sampler2D<float4> Tex3;
REMIXFX_READ(REMIXFX_TEX_FireGlow) Sampler2D<float4> Tex4;
REMIXFX_READ(REMIXFX_TEX_GlowCircle01) Sampler2D<float4> Tex5;
REMIXFX_READ(REMIXFX_TEX_LensStreakSmudge) Sampler2D<float4> Tex6;
REMIXFX_READ(REMIXFX_TEX_LensGlow01) Sampler2D<float4> Tex7;
REMIXFX_READ(REMIXFX_TEX_LensFlareRays01) Sampler2D<float4> Tex8;
REMIXFX_READ(REMIXFX_TEX_LensFlareCenter) Sampler2D<float4> Tex9;
REMIXFX_READ(REMIXFX_TEX_SpikeFlare01) Sampler2D<float4> Tex10;

float3 sampleSlot(uint slot, float2 uv) {
  switch (slot) {
  case 0u: return Tex0.SampleLevel(uv, 0.0f).rgb;
  case 1u: return Tex1.SampleLevel(uv, 0.0f).rgb;
  case 2u: return Tex2.SampleLevel(uv, 0.0f).rgb;
  case 3u: return Tex3.SampleLevel(uv, 0.0f).rgb;
  case 4u: return Tex4.SampleLevel(uv, 0.0f).rgb;
  case 5u: return Tex5.SampleLevel(uv, 0.0f).rgb;
  case 6u: return Tex6.SampleLevel(uv, 0.0f).rgb;
  case 7u: return Tex7.SampleLevel(uv, 0.0f).rgb;
  case 8u: return Tex8.SampleLevel(uv, 0.0f).rgb;
  case 9u: return Tex9.SampleLevel(uv, 0.0f).rgb;
  case 10u: return Tex10.SampleLevel(uv, 0.0f).rgb;
  default: return float3(0.0f);
  }
}

// Fraction of a source the scene leaves visible: 3x3 taps of linear depth around it.
float sourceVisibility(float2 uv, float distance) {
  if (!remixFxHasInput(REMIXFX_INPUT_LINEAR_DEPTH)) {
    return 1.0f;
  }
  uint w = 0u;
  uint h = 0u;
  RemixFxLinearDepth.GetDimensions(w, h);
  const float2 texel = 1.0f / float2(max(w, 1u), max(h, 1u));
  const float margin = remixFxParam(kOcclusionMargin);
  const float missDepth = abs(remixFxFrame.linearDepthMissValue);
  float visible = 0.0f;
  for (int y = -1; y <= 1; ++y) {
    for (int x = -1; x <= 1; ++x) {
      const float2 tapUv = uv + float2(x, y) * texel * 3.0f;
      if (any(tapUv < 0.0f) || any(tapUv > 1.0f)) {
        visible += 1.0f;
        continue;
      }
      const float sceneZ = abs(RemixFxLinearDepth.SampleLevel(RemixFxSceneSampler, tapUv, 0.0f));
      const bool miss = sceneZ == 0.0f || sceneZ >= missDepth * 0.999f;
      visible += (miss || sceneZ >= distance * (1.0f - margin)) ? 1.0f : 0.0f;
    }
  }
  return visible / 9.0f;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
  const uint2 pixel = tid.xy;
  uint ow = 0u;
  uint oh = 0u;
  OutputColor.GetDimensions(ow, oh);
  if (pixel.x >= ow || pixel.y >= oh) {
    return;
  }
  const float2 uv = (float2(pixel) + 0.5f) / float2(ow, oh);
  const float4 source = InputColor.SampleLevel(uv, 0.0f);
  const float strength = remixFxParam(kStrength);
  const uint count = min(uint(remixFxParam(kCount) + 0.5f), 32u);
  if (strength <= 0.0f || count == 0u) {
    OutputColor[pixel] = source;
    return;
  }

  // Positions in screen heights from the centre, x right and y down.
  const float aspect = float(ow) / float(max(oh, 1u));
  const float2 p = float2((uv.x - 0.5f) * aspect, uv.y - 0.5f);

  float2 sourcePos[4];
  float sourceWeight[4];
  for (uint s = 0u; s < 4u; ++s) {
    const float4 light = remixFxParam4(kLight0 + 4u * s);
    sourcePos[s] = float2((light.x - 0.5f) * aspect, light.y - 0.5f);
    sourceWeight[s] = light.z > 0.0f ? light.z * sourceVisibility(light.xy, light.w) : 0.0f;
  }

  const float sizeScale = remixFxParam(kSize);
  float3 added = float3(0.0f);
  for (uint i = 0u; i < count; ++i) {
    const float4 a = remixFxParam4(kSprite0 + 8u * i);
    const float4 b = remixFxParam4(kSprite0 + 8u * i + 4u);
    const uint packed = uint(a.w + 0.5f);
    const uint src = min(packed / 16u, 4u - 1u);
    const float weight = sourceWeight[src];
    if (weight <= 0.0f) {
      continue;
    }
    const float2 l = sourcePos[src];
    const float2 centre = l * (1.0f - a.x);
    const float2 halfSize = max(float2(a.y, a.z) * 0.5f * sizeScale, float2(1e-4f, 1e-4f));
    float2 d = p - centre;
    // Flag 1: the sprite turns with the light-to-centre axis.
    if ((uint(b.w + 0.5f) & 1u) != 0u && dot(l, l) > 1e-8f) {
      const float2 axis = normalize(-l);
      d = float2(dot(d, float2(axis.y, -axis.x)), dot(d, axis));
    }
    const float2 suv = d / (2.0f * halfSize) + 0.5f;
    if (any(suv < 0.0f) || any(suv > 1.0f)) {
      continue;
    }
    added += sampleSlot(packed % 16u, suv) * b.rgb * weight;
  }
  OutputColor[pixel] = float4(source.rgb + added * strength, source.a);
}
