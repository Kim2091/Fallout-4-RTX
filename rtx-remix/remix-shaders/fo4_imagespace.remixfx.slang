//! remixfx effect.id      = fo4_imagespace
//! remixfx effect.name    = Fallout 4 ImageSpace
//! remixfx effect.domain  = display
//! remixfx effect.enabled = false
//! remixfx param.strength = float 1 [0..1] step 0.01
//! remixfx param.strength.tooltip = How much of the game's screen effect is applied. 0 leaves the image alone.
//! remixfx param.category = Game (set by the plugin)
//! remixfx param.fade = color4 1 1 1 0
//! remixfx param.fade.gameValue = __fo4.imod.fade
//! remixfx param.fade.tooltip = Fade colour and amount (the explosion's white flash).
//! remixfx param.tint = color4 1 1 1 0
//! remixfx param.tint.gameValue = __fo4.imod.tint
//! remixfx param.tint.tooltip = Tint colour and amount, applied to the luminance.
//! remixfx param.cinematic = float3 1 1 1 [0..8] step 0.01
//! remixfx param.cinematic.gameValue = __fo4.imod.cinematic
//! remixfx param.cinematic.tooltip = Saturation, brightness and contrast multipliers.
//! remixfx param.blur = float 0 [0..16] step 0.05
//! remixfx param.blur.gameValue = __fo4.imod.blur
//! remixfx param.blur.tooltip = Blur radius in the game's units (pixels at 1080p).
//! remixfx param.doubleVision = float 0 [0..1] step 0.01
//! remixfx param.doubleVision.gameValue = __fo4.imod.doubleVision
//! remixfx param.radial = float3 0 0.5 0.5 [0..1] step 0.01
//! remixfx param.radial.gameValue = __fo4.imod.radialBlur
//! remixfx param.radial.tooltip = Radial blur strength and centre (screen UV), as the game's ImageSpace modifier has them.
//! remixfx param.radialShape = float4 0 0 0 0 [0..100] step 0.01
//! remixfx param.radialShape.gameValue = __fo4.imod.radialShape
//! remixfx param.radialShape.tooltip = Where the radial blur reaches: ramp up, start, ramp down, down start (the game's values). The blur begins at the start distance from the centre and grows outward; the middle stays sharp.
//! remixfx param.category = Distortion
//! remixfx param.distortion = float 1 [0..4] step 0.05
//! remixfx param.distortion.tooltip = How strongly the game's heat-haze and shockwave shells (Remix distortion volumes) bend the view behind them.
//! remixfx param.category = Lens (set by the plugin)
//! remixfx param.bloom = float 0 [0..4] step 0.01
//! remixfx param.bloom.gameValue = __fo4.imod.bloom
//! remixfx param.bloom.tooltip = Bloom on bright parts of the image: the game's bloom scale (about 0.4 at rest, more during an explosion). This is the only bloom; Remix's own is off.
//! remixfx param.flare = float 0 [0..4] step 0.01
//! remixfx param.flare.gameValue = __fo4.imod.flare
//! remixfx param.flare.tooltip = Horizontal lens streak from bright parts of the image (an explosion's flare).
//! remixfx param.lensThreshold = float 0.55 [0..1] step 0.01
//! remixfx param.lensThreshold.tooltip = Display brightness above which a pixel feeds the bloom and the streak.
//! remixfx param.bloomStrength = float 0.4 [0..2] step 0.05
//! remixfx param.bloomStrength.tooltip = How much of the game's bloom is added. 0 turns the bloom off. At 1 a bright sky lays a white veil over the whole picture.
//! remixfx param.category = Game colour grading (set by the plugin)
//! remixfx param.tableSlots = float4 0 0 0 0 [0..256] step 0.01
//! remixfx param.tableSlots.gameValue = __fo4.lut.slots
//! remixfx param.tableSlots.tooltip = The game's colour tables in use: for each of four, twice its row in the table image plus its weight. All 0 = no table.
//! remixfx param.tableStrength = float 1 [0..1] step 0.01
//! remixfx param.tableStrength.gameValue = __fo4.lut.strength
//! remixfx param.tableStrength.tooltip = How much of the game's colour grading is applied.
//! remixfx param.tableBrightness = float 0.25 [0..1] step 0.01
//! remixfx param.tableBrightness.gameValue = __fo4.lut.brightness
//! remixfx param.tableBrightness.tooltip = How much of the tables' brightness change is kept. 1 is the game's table unchanged, 0 changes only the colours.

// The bloom and the streak: a bright pass at half size, a pyramid down to 1/16
// and back up (the bloom), and a long horizontal smear of the quarter-size
// level (the streak). Each costs a few small dispatches and nothing shows while
// both amounts are 0.
//! remixfx texture.bloom1 = rgba16f div 2
//! remixfx texture.bloom2 = rgba16f div 4
//! remixfx texture.bloom3 = rgba16f div 8
//! remixfx texture.bloom4 = rgba16f div 16
//! remixfx texture.streak = rgba16f div 4
// The game's colour tables, written by the plugin from the user's game files: 128 strips of 256x16, the first neutral.
//! remixfx texture.colourTables.file = fo4_imagespace/colour_tables.dds
//! remixfx texture.colourTables.srgb = false
//! remixfx texture.colourTables.repeat = false
//! remixfx pass.prefilter = entry prefilterMain over bloom1 write bloom1
//! remixfx pass.down2     = entry down2Main     over bloom2 read bloom1 write bloom2
//! remixfx pass.down3     = entry down3Main     over bloom3 read bloom2 write bloom3
//! remixfx pass.down4     = entry down4Main     over bloom4 read bloom3 write bloom4
//! remixfx pass.streak    = entry streakMain    over streak read bloom2 write streak
//! remixfx pass.up3       = entry up3Main       over bloom3 read bloom4 write bloom3
//! remixfx pass.up2       = entry up2Main       over bloom2 read bloom3 write bloom2
//! remixfx pass.up1       = entry up1Main       over bloom1 read bloom2 write bloom1
//! remixfx pass.main      = entry main          over output read bloom1 read streak read colourTables write output

// Fallout 4's ImageSpace modifiers (IMAD records: explosion flashes, damage
// and radiation blur and tint, concussion double vision) as a post effect on
// the path-traced image. FO4RemixPlugin sets the __fo4.imod.* game values
// from the game's blended ImageSpace state, less the weather's and location's
// base, which goes to the tone mapper's grade (__grade.*); while a value is set
// it replaces the parameter here (see Remix Plus docs/RemixFx.md, "Binding a
// parameter to a game value"). Without the plugin the defaults leave the
// image unchanged. The order follows the game's: blurs on the scene, then
// the cinematic adjustment, the tint, the fade and the colour tables. The game's refraction
// shells arrive as Remix distortion volumes (binding 17) and bend the lookup
// first.

#include "remixfx_bindings.slangh"

static const uint kStrength = 0u;
static const uint kFade = 1u;
static const uint kTint = 5u;
static const uint kCinematic = 9u;
static const uint kBlur = 12u;
static const uint kDoubleVision = 13u;
static const uint kRadial = 14u;
static const uint kRadialShape = 17u;
static const uint kDistortion = 21u;
static const uint kBloom = 22u;
static const uint kFlare = 23u;
static const uint kLensThreshold = 24u;
static const uint kBloomStrength = 25u;
static const uint kTableSlots = 26u;
static const uint kTableStrength = 30u;
static const uint kTableBrightness = 31u;
static const float kTableRows = 128.0f;

REMIXFX_READ(REMIXFX_TEX_bloom1)  Texture2D<float4>   Bloom1;
REMIXFX_WRITE(REMIXFX_TEX_bloom1) RWTexture2D<float4> Bloom1Out;
REMIXFX_READ(REMIXFX_TEX_bloom2)  Texture2D<float4>   Bloom2;
REMIXFX_WRITE(REMIXFX_TEX_bloom2) RWTexture2D<float4> Bloom2Out;
REMIXFX_READ(REMIXFX_TEX_bloom3)  Texture2D<float4>   Bloom3;
REMIXFX_WRITE(REMIXFX_TEX_bloom3) RWTexture2D<float4> Bloom3Out;
REMIXFX_READ(REMIXFX_TEX_bloom4)  Texture2D<float4>   Bloom4;
REMIXFX_WRITE(REMIXFX_TEX_bloom4) RWTexture2D<float4> Bloom4Out;
REMIXFX_READ(REMIXFX_TEX_streak)  Texture2D<float4>   Streak;
REMIXFX_WRITE(REMIXFX_TEX_streak) RWTexture2D<float4> StreakOut;
REMIXFX_READ(REMIXFX_TEX_colourTables) Sampler2D<float4> ColourTables;

bool lensActive() {
  return remixFxParam(kBloom) > 0.0f || remixFxParam(kFlare) > 0.0f;
}

float2 passUv(uint2 pixel) {
  return (float2(pixel) + 0.5f) / float2(max(cb.dispatchSize, uint2(1u, 1u)));
}

float2 coarserTexel() {
  return 1.0f / float2(max(cb.dispatchSize / 2u, uint2(1u, 1u)));
}

float3 downsample(Texture2D<float4> source, float2 uv, float2 texel) {
  float3 r = source.SampleLevel(RemixFxSceneLinearSampler, uv + float2(-texel.x, -texel.y), 0.0f).rgb;
  r += source.SampleLevel(RemixFxSceneLinearSampler, uv + float2(texel.x, -texel.y), 0.0f).rgb;
  r += source.SampleLevel(RemixFxSceneLinearSampler, uv + float2(-texel.x, texel.y), 0.0f).rgb;
  r += source.SampleLevel(RemixFxSceneLinearSampler, uv + float2(texel.x, texel.y), 0.0f).rgb;
  return r * 0.25f;
}

float3 upsampleTent(Texture2D<float4> source, float2 uv, float2 texel) {
  float3 r = source.SampleLevel(RemixFxSceneLinearSampler, uv, 0.0f).rgb * 4.0f;
  r += (source.SampleLevel(RemixFxSceneLinearSampler, uv + float2(texel.x, 0.0f), 0.0f).rgb +
        source.SampleLevel(RemixFxSceneLinearSampler, uv - float2(texel.x, 0.0f), 0.0f).rgb +
        source.SampleLevel(RemixFxSceneLinearSampler, uv + float2(0.0f, texel.y), 0.0f).rgb +
        source.SampleLevel(RemixFxSceneLinearSampler, uv - float2(0.0f, texel.y), 0.0f).rgb) * 2.0f;
  r += source.SampleLevel(RemixFxSceneLinearSampler, uv + texel, 0.0f).rgb +
       source.SampleLevel(RemixFxSceneLinearSampler, uv - texel, 0.0f).rgb +
       source.SampleLevel(RemixFxSceneLinearSampler, uv + float2(texel.x, -texel.y), 0.0f).rgb +
       source.SampleLevel(RemixFxSceneLinearSampler, uv + float2(-texel.x, texel.y), 0.0f).rgb;
  return r * (1.0f / 16.0f);
}

// Bright pass on display values with a soft knee, at half size.
[shader("compute")]
[numthreads(8, 8, 1)]
void prefilterMain(uint2 pixel : SV_DispatchThreadID) {
  if (any(pixel >= cb.dispatchSize)) {
    return;
  }
  if (!lensActive()) {
    Bloom1Out[pixel] = float4(0.0f, 0.0f, 0.0f, 1.0f);
    return;
  }
  const float2 uv = passUv(pixel);
  const float threshold = saturate(remixFxParam(kLensThreshold));
  const float knee = max(0.5f * threshold, 1e-3f);
  float3 sum = 0.0f;
  for (int y = 0; y < 2; ++y) {
    for (int x = 0; x < 2; ++x) {
      const float3 tap = max(InputColor.SampleLevel(uv + (float2(float(x), float(y)) - 0.5f) * cb.invImageSize, 0.0f).rgb, 0.0f);
      const float lum = dot(tap, float3(0.2126f, 0.7152f, 0.0722f));
      float c = clamp(lum - threshold + knee, 0.0f, 2.0f * knee);
      c = max(c * c / (4.0f * knee), lum - threshold) / max(lum, 1e-4f);
      sum += min(tap, 4.0f) * c;
    }
  }
  Bloom1Out[pixel] = float4(sum * 0.25f, 1.0f);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void down2Main(uint2 pixel : SV_DispatchThreadID) {
  if (any(pixel >= cb.dispatchSize)) return;
  Bloom2Out[pixel] = float4(downsample(Bloom1, passUv(pixel), coarserTexel()), 1.0f);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void down3Main(uint2 pixel : SV_DispatchThreadID) {
  if (any(pixel >= cb.dispatchSize)) return;
  Bloom3Out[pixel] = float4(downsample(Bloom2, passUv(pixel), coarserTexel()), 1.0f);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void down4Main(uint2 pixel : SV_DispatchThreadID) {
  if (any(pixel >= cb.dispatchSize)) return;
  Bloom4Out[pixel] = float4(downsample(Bloom3, passUv(pixel), coarserTexel()), 1.0f);
}

// The streak: the quarter-size bright pass smeared sideways over about a third
// of the screen with an exponential falloff, slightly blue-shifted at the ends
// as a lens flare is.
[shader("compute")]
[numthreads(8, 8, 1)]
void streakMain(uint2 pixel : SV_DispatchThreadID) {
  if (any(pixel >= cb.dispatchSize)) return;
  if (remixFxParam(kFlare) <= 0.0f) {
    StreakOut[pixel] = float4(0.0f, 0.0f, 0.0f, 1.0f);
    return;
  }
  const float2 uv = passUv(pixel);
  const float step = 1.0f / float(max(cb.dispatchSize.x, 1u));
  float3 sum = Bloom2.SampleLevel(RemixFxSceneLinearSampler, uv, 0.0f).rgb;
  float weight = 1.0f;
  for (uint i = 1u; i <= 24u; i++) {
    const float d = float(i) * float(i) * 0.5f;
    const float w = exp(-float(i) * 0.18f);
    const float3 shift = lerp(float3(1.0f, 1.0f, 1.0f), float3(0.75f, 0.9f, 1.25f), float(i) / 24.0f);
    sum += (Bloom2.SampleLevel(RemixFxSceneLinearSampler, uv + float2(d * step, 0.0f), 0.0f).rgb +
            Bloom2.SampleLevel(RemixFxSceneLinearSampler, uv - float2(d * step, 0.0f), 0.0f).rgb) * w * shift;
    weight += 2.0f * w;
  }
  StreakOut[pixel] = float4(sum / weight * 6.0f, 1.0f);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void up3Main(uint2 pixel : SV_DispatchThreadID) {
  if (any(pixel >= cb.dispatchSize)) return;
  Bloom3Out[pixel] = float4(Bloom3Out[pixel].rgb + upsampleTent(Bloom4, passUv(pixel), coarserTexel()), 1.0f);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void up2Main(uint2 pixel : SV_DispatchThreadID) {
  if (any(pixel >= cb.dispatchSize)) return;
  Bloom2Out[pixel] = float4(Bloom2Out[pixel].rgb + upsampleTent(Bloom3, passUv(pixel), coarserTexel()), 1.0f);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void up1Main(uint2 pixel : SV_DispatchThreadID) {
  if (any(pixel >= cb.dispatchSize)) return;
  Bloom1Out[pixel] = float4(Bloom1Out[pixel].rgb + upsampleTent(Bloom2, passUv(pixel), coarserTexel()), 1.0f);
}

float3 sampleColor(float2 uv) {
  return InputColor.SampleLevel(clamp(uv, 0.0f, 1.0f), 0.0f).rgb;
}

float luminance(float3 c) {
  return dot(c, float3(0.2126f, 0.7152f, 0.0722f));
}

float3 displayEncode(float3 c) {
  return lerp(1.055f * pow(max(c, 0.0031308f), 1.0f / 2.4f) - 0.055f, c * 12.92f, step(c, 0.0031308f));
}

float3 displayDecode(float3 c) {
  return lerp(pow((max(c, 0.04045f) + 0.055f) / 1.055f, 2.4f), c / 12.92f, step(c, 0.04045f));
}

// One 16x16x16 table at a display colour. Red and green are filtered by the sampler, blue between two tiles.
float3 sampleTable(float row, float3 c) {
  const float3 p = c * 15.0f;
  const float tile = min(floor(p.b), 14.0f);
  const float2 uv = float2((p.r + 0.5f + tile * 16.0f) / 256.0f, (row * 16.0f + p.g + 0.5f) / (kTableRows * 16.0f));
  return lerp(ColourTables.SampleLevel(uv, 0.0f).rgb,
              ColourTables.SampleLevel(uv + float2(1.0f / 16.0f, 0.0f), 0.0f).rgb, p.b - tile);
}

// The game's colour tables on a linear display colour. The game samples them with its gamma-encoded picture, shows
// the result as it is and blends up to four by weight (weather and time of day).
// Of the tables' own brightness change only a share is kept: they were made for a picture with brighter shadows, and
// in full they would crush ours.
float3 applyTables(float3 color, float4 slots, float strength) {
  const float3 base = saturate(color);
  const float3 shown = displayEncode(base);
  float3 graded = 0.0f;
  float total = 0.0f;
  for (uint i = 0u; i < 4u; i++) {
    const float row = floor(slots[i] * 0.5f);
    const float weight = slots[i] - 2.0f * row;
    if (weight > 0.0f) {
      graded += sampleTable(row, shown) * weight;
      total += weight;
    }
  }
  graded /= max(total, 1e-4f);
  const float before = luminance(shown);
  const float after = luminance(graded);
  const float target = lerp(before, after, saturate(remixFxParam(kTableBrightness)));
  // Scaling keeps the table's saturation. It is capped, so a nearly black result cannot blow up; grey fills the rest.
  const float scale = min(target / max(after, 1e-4f), 1.5f);
  graded = saturate(graded * scale + (target - after * scale));
  // Light above white (an HDR display) is outside the tables and stays on top.
  return displayDecode(lerp(shown, graded, strength)) + (color - base);
}

// The screen position of a view direction.
float2 directionUv(float3 dir) {
  const float4 clip = mul(remixFxFrame.viewToProjection, float4(dir, 0.0f));
  const float2 ndc = clip.xy / max(abs(clip.w), 1e-4f);
  return float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint2 pixel : SV_DispatchThreadID) {
  if (any(pixel >= cb.imageSize)) {
    return;
  }

  const float2 uv = (float2(pixel) + 0.5f) * cb.invImageSize;
  const float4 source = InputColor.SampleLevel(uv, 0.0f);
  const float strength = remixFxParam(kStrength);

  // Distortion volumes (the game's refraction shells): inside a sphere's
  // outline, and only where the scene lies behind the sphere, the view
  // direction is pulled toward the sphere's centre, most at mid radius, with a ripple.
  float2 lookup = uv;
  if (remixFxHasInput(REMIXFX_INPUT_DISTORTION_VOLUMES) && remixFxParam(kDistortion) > 0.0f) {
    const float3 dir = remixFxViewDirection(uv, false);
    const float sceneDistance = remixFxHasInput(REMIXFX_INPUT_LINEAR_DEPTH)
      ? abs(remixFxLoadLinearDepth(uv)) / max(abs(dir.z), 1e-4f)
      : 1e30f;
    float3 pull = float3(0.0f, 0.0f, 0.0f);
    for (uint i = 0u; i < remixFxFrame.distortionVolumeCount; i++) {
      const RemixFxDistortionVolume volume = RemixFxDistortionVolumes[i];
      const float3 centre = mul(remixFxFrame.worldToView, float4(volume.position, 0.0f)).xyz;
      const float along = dot(dir, centre);
      const float radius2 = volume.radius * volume.radius;
      const float miss2 = dot(centre, centre) - along * along;
      // The game draws a refraction shell's outside only, so a camera inside it sees no bend.
      if (along <= 0.0f || miss2 >= radius2 || dot(centre, centre) <= radius2) {
        continue;
      }
      const float entry = along - sqrt(radius2 - miss2);
      if (entry > sceneDistance) {
        continue;
      }
      const float x = sqrt(miss2 / radius2);
      const float ripple = 1.0f + 0.35f * sin(x * 18.0f - cb.timeSeconds * 9.0f);
      pull += (normalize(centre) - dir) *
        min(volume.strength * remixFxParam(kDistortion) * 0.35f * sqrt(1.0f - x * x) * x * ripple, 0.5f);
    }
    if (any(pull != 0.0f)) {
      const float2 offset = directionUv(dir + pull) - directionUv(dir);
      // Never past the picture's edge, whose last pixels would be drawn out into streaks (a shell beside the camera).
      const float2 room = select(offset > 0.0f, 1.0f - uv, uv);
      lookup = uv + offset * room / max(room + abs(offset), 1e-6f);
    }
  }
  float3 color = sampleColor(lookup);

  // Radial blur, as the game's own pass computes it (Fallout4 - Shaders.ba2, the radial blur pixel shader; the same
  // formula as Fallout 3 / New Vegas ISRBLUR). Distance d from the centre in screen UV; past "start" the blur grows
  // as strength * (1 - 1 / (1 + rampUp * (d - start))), and past "down start" the same curve with "ramp down" is
  // taken off again. The result is a half length in UV along the line to the centre, sampled symmetrically. With a
  // small ramp up (a scope's 0.1) the middle stays sharp and the edge moves only a few pixels; a large one (a
  // teleport's 100) smears the whole screen.
  const float3 radial = remixFxParam3(kRadial);
  if (radial.x > 0.0f) {
    const float4 shape = max(remixFxParam4(kRadialShape), 0.0f);  // rampUp, start, rampDown, downStart
    const float2 toCentre = radial.yz - lookup;
    const float d = length(toCentre);
    const float up = d > shape.y ? radial.x * (1.0f - 1.0f / (1.0f + shape.x * (d - shape.y))) : 0.0f;
    const float down = d > shape.w ? radial.x * (1.0f - 1.0f / (1.0f + shape.z * (d - shape.w))) : 0.0f;
    const float halfLength = max(up - down, 0.0f);
    // Nothing to do under a quarter pixel; the game's highest quality takes 21 taps over +-halfLength.
    if (d > 1e-5f && halfLength * float(cb.imageSize.y) > 0.25f) {
      const float2 stride = toCentre / d * (halfLength / 10.0f);
      float3 sum = color;
      for (int i = 1; i <= 10; i++) {
        sum += sampleColor(lookup + stride * float(i));
        sum += sampleColor(lookup - stride * float(i));
      }
      color = sum / 21.0f;
    }
  }

  // Blur: two rings of eight taps at the radius and half of it.
  const float blur = remixFxParam(kBlur) * float(cb.imageSize.y) / 1080.0f;
  if (blur > 0.01f) {
    float3 sum = color;
    for (uint i = 0u; i < 8u; i++) {
      const float angle = float(i) * 0.785398f;
      const float2 dir = float2(cos(angle), sin(angle)) * cb.invImageSize;
      sum += sampleColor(lookup + dir * blur);
      sum += sampleColor(lookup + dir.yx * float2(-1.0f, 1.0f) * blur * 0.5f);
    }
    color = sum / 17.0f;
  }

  // Double vision: a second image offset sideways.
  const float doubleVision = remixFxParam(kDoubleVision);
  if (doubleVision > 0.0f) {
    color = lerp(color, sampleColor(lookup + float2(doubleVision * 0.03f, 0.0f)), 0.5f * min(doubleVision * 4.0f, 1.0f));
  }

  // Bloom and lens streak, before the colour adjustments, as the game's HDR pass does. This pass sees the
  // tonemapped display image, so the light is screen-blended: a pixel near white keeps its detail instead of
  // being pushed past 1 and clipped, and the glow shows where the image is darker.
  if (lensActive()) {
    const float3 light =
      Bloom1.SampleLevel(RemixFxSceneLinearSampler, lookup, 0.0f).rgb * (2.0f * max(remixFxParam(kBloom), 0.0f) * remixFxParam(kBloomStrength)) +
      Streak.SampleLevel(RemixFxSceneLinearSampler, lookup, 0.0f).rgb * max(remixFxParam(kFlare), 0.0f);
    const float3 base = saturate(color);
    color = color - base + (1.0f - (1.0f - base) * exp(-max(light, 0.0f)));
  }

  // The colour steps run on gamma-encoded values, as the game's do on its
  // display image: on linear values a fade of 0.1 lifts black to about a third
  // of the way to white on screen (a grey veil that outlasts the flash), and
  // contrast pivots about a much brighter "mid grey".
  // Brightness is a light multiplier and stays linear (x2.4 at a Fat Man's
  // peak; on gamma values that would be about x7 in light).
  const float3 cinematic = remixFxParam3(kCinematic);
  color *= cinematic.y;
  color = pow(max(color, 0.0f), 1.0f / 2.2f);

  // Cinematic: saturation and contrast about mid grey.
  color = lerp(luminance(color).xxx, color, cinematic.x);
  color = max((color - 0.5f) * cinematic.z + 0.5f, 0.0f);

  const float4 tint = remixFxParam4(kTint);
  color = lerp(color, luminance(color) * tint.rgb, saturate(tint.a));

  const float4 fade = remixFxParam4(kFade);
  color = lerp(color, pow(max(fade.rgb, 0.0f), 1.0f / 2.2f), saturate(fade.a));
  color = pow(max(color, 0.0f), 2.2f);

  // Last, as in the game. Skipped whole without a table, so the image is then exactly the one above.
  const float4 slots = remixFxParam4(kTableSlots);
  const float tableStrength = saturate(remixFxParam(kTableStrength));
  if (tableStrength > 0.0f && any(slots > 0.0f)) {
    color = applyTables(color, slots, tableStrength);
  }

  OutputColor[pixel] = float4(lerp(source.rgb, color, strength), source.a);
}
