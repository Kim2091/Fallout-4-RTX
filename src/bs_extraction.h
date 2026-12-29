#pragma once

#include "fill_lights.h"
#include "fixture_lights.h"
#include "light_record.h"  // ExtractedLight
#include "material_class.h"  // MaterialTable::Layers
#include "palette_row_groups.h"  // PaletteRowGroups::RowLook
#include "placed_shapes.h"  // PlacedShapes::Part
#include "remix/remix_c.h"
#include <vector>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <d3d11.h>

struct ExtractedTexture;

// [Performance] VNextTextures with a 1.7 runtime: a diffuse whose CPU bake
// (luminance alpha, palette remap, metal floor) the runtime does on the GPU
// instead (the research notes, section 3). The texture's
// `pixels` are the engine's blocks, uploaded under sourceHash; the material
// names the texture's own hash, the one the CPU bake is uploaded under, and
// its remixapi_MaterialInfoMappingEXT makes the albedo under that hash
// (remixapi_MaterialInfoMappingAlbedoEXT::madeHash).
struct AlbedoMapping {
    uint64_t sourceHash  = 0;
    // Opacity = max(R, G, B), as DiffuseAlphaFromLuminance_Apply.
    bool     maxRgbAlpha = false;
    // Per-channel floor (0..1, gamma) after the tint, for the metal luminance
    // floor. 0 = none.
    float    floorValue  = 0.0f;
    uint32_t tintRGB     = 0xFFFFFFu;  // multiplied in before the floor
    // The engine's palette lookup (PaletteRemap_Apply): u = pow(input, 1/2.2)
    // of the sampled input channel, the LUT read in linear space, times 1.8 x
    // input for the blended hair shade. paletteHash 0 = no palette.
    uint64_t paletteHash      = 0;
    float    paletteRow       = 0.0f;
    uint32_t paletteInput     = 0;     // REMIXAPI_PALETTE_INPUT_*
    bool     paletteInputSrgb = false; // the engine samples the diffuse through an sRGB view
    float    paletteShade     = 0.0f;
    // [Effects] PaletteAlpha: opacity = clamp(alpha * alphaScale + alphaBias),
    // the mapping's alpha slot scale and bias. alphaScale 0 = no ramp.
    float    alphaScale       = 0.0f;
    float    alphaBias        = 0.0f;
    // The decoded LUT (mip 0), uploaded once under paletteHash.
    std::shared_ptr<const ExtractedTexture> paletteTexture;
};

struct ExtractedTexture {
    // Retained, producer-flushed DXVK view; mutually exclusive with pixels.
    std::shared_ptr<void> gpuTexture;
    // REMIXAPI_TEXTURE_ENCODING_* the runtime decodes for gpuTexture, or for
    // `pixels` kept as the engine stores them ([Performance] VNextTextures:
    // a smoothness or normal map, through remixapi_TextureInfoHostImportEXT).
    uint32_t importEncoding = 0;
    // Nonzero: `pixels` are the engine's blocks in this VkFormat, one that
    // remixapi_Format has no value for (BC1 with alpha, BC2, BC4), uploaded
    // through remixapi_TextureInfoHostImportEXT::vkFormat. The sRGB variant
    // when dxgiFormat is sRGB; the upload of an albedo takes the UNORM one.
    uint32_t vkFormat = 0;
    // The decode workers decoded or converted the texels (the RGBA8 path),
    // for the [PluginTexture] counters.
    bool cpuDecoded = false;
    // Kept as the engine stores them by [Performance] VNextTextures; the old
    // path decodes them. Never written to the disk cache.
    bool vnextAsIs = false;
    // Set: `pixels` are the blocks the runtime makes this albedo from (see
    // AlbedoMapping). They are uploaded under albedoMapping->sourceHash.
    std::shared_ptr<const AlbedoMapping> albedoMapping;
    // InPlaceTextureUpgrade: the D3D11 resource identity gpuTexture was
    // prepared from (0 = not keyed by engine identity). A Remix-side handle
    // already live under `hash` with a different identity is re-pointed at
    // this texture in place instead of being kept as is.
    uint64_t sourceIdentity = 0;
    uint64_t hash;
    uint32_t width;            // Mip 0 dimensions
    uint32_t height;
    DXGI_FORMAT dxgiFormat;
    uint32_t mipLevels = 1;    // Number of mip levels packed in `pixels`. >=1.
    std::vector<uint8_t> pixels;  // Tightly packed mip chain: mip0, mip1, ... mipN-1.
                                  // Each mip's dimensions are max(1, w>>i) and max(1, h>>i).
                                  // Format is uniform across all mips (post-decompression
                                  // and post-process this is RGBA8 for BC source textures).
};

// Texture supply list for SubmitDrawable (2026-07-14). Entries SHARE the CPU
// pixel cache's chains instead of copying them: a 2048^2 chain is ~22 MiB and
// the old value-vector paid that memcpy once per supplied slot per submit --
// the dominant per-submit cost after the parse (10-35ms big-merge submits).
// shared_ptr rather than a raw borrow because the cache can erase an entry
// while a supply list is alive in the same tick (superseded-resolution
// variant eviction fires from a sibling slot's decode landing mid-pass);
// shared ownership keeps the pixels valid through SubmitDrawable regardless.
// All producers/consumers are game-thread; refcounting is atomic anyway.
using TextureSupply = std::vector<std::shared_ptr<const ExtractedTexture>>;

// The engine's own vertex records of a parsed static shape and their layout,
// for the v-next mesh path ([Performance] VNextMeshes,
// the research notes). The runtime decodes `bytes` on the
// GPU with the formats below into what the parser decodes on the CPU into
// remixapi_HardcodedVertex. Immutable once built; shared by every mesh cut
// from the shape (precombine segments). Only built for layouts the GPU decode
// reproduces: static positions (no dynamicVertices), texture coordinates and
// normals inside the record.
struct EngineVertexSource {
    std::vector<uint8_t> bytes;     // vertexCount * stride, after the parser's padding reset
    uint32_t vertexCount  = 0;
    uint32_t stride       = 0;      // bytes, a multiple of 4
    uint32_t positionFormat = 0;    // VkFormat value: half4 or float3, at offset 0
    uint32_t uvOffset     = 0;      // R16G16_SFLOAT
    uint32_t normalOffset = 0;      // R8G8B8A8_UNORM, scale 2 bias -1
    int32_t  colorOffset  = -1;     // R8G8B8A8_UNORM; -1 = no color (white), as the parser
    // RemixRenderer::VertexContentHash of the parser's decoded vertices. A
    // mesh whose vertices hash differently at submit was changed after the
    // parse and takes the CreateMesh path.
    uint64_t decodedHash  = 0;
};

// ExtractedMesh::skinTier values ([Skin], the research notes).
enum : uint8_t {
    kSkinTier_None   = 0,
    kSkinTier_Skin   = 1,  // head, body, hands (and creature bodies)
    kSkinTier_Flesh  = 2,  // mouth interior, teeth, tongue
    kSkinTier_Eye    = 3,  // eyeball
    kSkinTier_Cornea = 4,  // EyesHumanWet shell
};

struct ExtractedMesh {
    uint64_t hash = 0;
    // Shape and diffuse names for diagnostics ([BadPositions]); may be empty.
    char debugName[48] = "";
    char debugTexture[96] = "";
    // [Replacements] asset names (asset_keys.h). meshAssetName is set for a
    // shape of a reference; empty means the submit names the mesh by its
    // content (geom|...). materialAssetName is empty when the material has no
    // stable name (the runtime then keys it by its content hash).
    std::string meshAssetName;
    std::string materialAssetName;
    // [Replacements] SplitPlacedShapes: the listed shapes in a baked mesh. Null = not looked for yet.
    std::shared_ptr<const std::vector<PlacedShapes::Part>> placedParts;
    std::vector<remixapi_HardcodedVertex> vertices;
    std::vector<uint32_t> indices;
    float worldTransform[3][4] = {}; // row-major 3x4 for remixapi_Transform
    uint64_t diffuseTextureHash = 0;    // 0 = no texture
    uint64_t normalTextureHash = 0;     // 0 = no texture
    uint64_t roughnessTextureHash = 0;  // 0 = no texture (FO4 smoothness/spec mask)
    uint64_t emissiveTextureHash = 0;   // 0 = no glow map (from BSLightingShaderMaterialGlowmap)
    uint64_t heightTextureHash = 0;     // 0 = no height map ([Displacement], heightmaps.h)
    float emissiveColorR = 0.0f;        // Emissive color R from BSLightingShaderProperty (0-1)
    float emissiveColorG = 0.0f;        // Emissive color G
    float emissiveColorB = 0.0f;        // Emissive color B
    float emissiveIntensity = 0.0f;     // fEmitColorScale from BSLightingShaderProperty
    bool alphaTestEnabled = false;  // true if NiAlphaProperty has alpha test
    int alphaTestType = 7;          // Remix/VkCompareOp value (7 = Always = no test)
    uint8_t alphaTestRef = 128;     // Alpha reference value (0-255)

    // Alpha blend state (NiAlphaProperty bits 0, 1-4, 5-8 -> VkBlendFactor).
    // When alphaBlendEnabled is true, Remix applies per-instance blend via
    // InstanceInfoBlendEXT chained at DrawInstance time. Material flips
    // opaqueExt.useDrawCallAlphaState=1 so the instance state wins over
    // the material-level alpha test defaults.
    bool alphaBlendEnabled = false;
    uint32_t srcColorBlendFactor = 1;  // VK_BLEND_FACTOR_ONE
    uint32_t dstColorBlendFactor = 0;  // VK_BLEND_FACTOR_ZERO

    // Visual effect ([Effects]): effect-shader mesh or particle system. The
    // renderer draws it per frame with DrawInstance (never retained), only
    // while the engine draws it, and keeps it out of OMM baking and Hi-Z.
    bool isEffect = false;
    // A see-through effect mesh that is sent like a particle. [Effects] GlowSheets: the game draws it
    // unlit (distant clouds, mist, flames); its light is its picture x its opacity, which the runtime
    // works out for particles only. [Effects] LitSheets: it takes its light layer by layer.
    bool glowSheet = false;
    // [Effects] SoftDepth: over how many units before the surface behind it the game fades the effect out
    // (Soft_Effect), 0 = no value of its own. addedSoft: a glowing mesh the game adds to its picture that
    // does; the runtime fades particles only.
    float softDepth = 0.0f;
    bool addedSoft = false;
    // Particle system: one private mesh per drawable (never shared), of
    // particleCapacity quads, refreshed each frame from the captured
    // particles (Effects::TakeParticles). Vertices are in Beth space; the
    // transform is the plain Beth->Remix mirror.
    bool isParticleSystem = false;
    // [Foliage] WindAnimation: a loose Tree_Anim shape (private mesh, drawn
    // per frame while it may sway). windTreeParams = the per-model part of
    // the game's TreeParams, read by the resolver on the game thread
    // (FoliageWindCapture::GetTreeStatic): height scale, leaf amplitude
    // before the distance fade, leaf frequency.
    bool windTree = false;
    float windTreeParams[3] = { 0.0f, 0.0f, 0.0f };
    // [Foliage] WindGrass: engine grass whose vertex alpha moves it in the
    // game. grassWindWeight = the fit of alpha^2 / 2 (c, gx, gy, gz; mesh
    // axes, FoliageWind::FitGrassWeights); grassBlockSum = the grass block's
    // world origin x + y (game units), for the placements' phase.
    bool grassWind = false;
    float grassWindWeight[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    double grassBlockSum = 0.0;
    uint32_t particleCapacity = 0;
    // [Effects] PaletteRowBands: the palette albedo is made as this many
    // bands of rows from paletteRowStart to paletteRowEnd (0 = one row).
    uint32_t paletteBands = 0;
    // [Effects] SkyLitParticles: the runtime lights this particle system with
    // the sky's light too (remixapi_MaterialInfoOpaqueSkyLitParticleEXT).
    bool skyLitParticle = false;
    // [Effects] SmokeInReflections: the particle system hangs under the
    // player's own 3D (third person: the weapon's smoke, effects on the
    // body), read by the resolver. Such systems get no traced copy for
    // reflections.
    bool playerOwned = false;
    float paletteRowStart = 0.0f;
    float paletteRowEnd = 1.0f;
    // Animated alpha ([Effects] AnimatedAlpha): the NiAlphaProperty threshold
    // (and the property alpha) change every frame. Private mesh; the material
    // takes its alpha state from the instance; OnFrame applies the live values.
    bool animatedAlpha = false;

    // Decal tag (set by lighting_static resolver from BSLightingShaderProperty
    // shader-flag bit). When true, OnFrame ORs REMIXAPI_INSTANCE_CATEGORY_BIT_
    // DECAL_STATIC into the instance categoryFlags so dxvk-remix applies decal
    // depth-offset Z-fight prevention.
    bool isDecal = false;
    // The vertices carry the material UV transform ([Materials] MaterialUvTransform).
    bool uvTransformApplied = false;
    // A hair-type shape: scalp hair, beards, brows and hairlines (the shared
    // HairColor LUT or the HairTint material class). Set by lighting_static.
    bool isHair = false;
    // Sent as a hair card ([Materials] HairCards): a cutout without blending,
    // tagged REMIXAPI_INSTANCE_CATEGORY_BIT_HAIR_CARDS.
    bool isHairCard = false;
    // The shader multiplies the vertex-colour alpha into the opacity: a decal
    // with SLSF1 Vertex_Alpha (bit 3; [Materials] DecalFix), or any
    // grayscale-to-palette mesh ([Materials] PaletteVertexAlpha; the palette
    // PS always multiplies t0.a by the vertex alpha). OnFrame modulates the
    // texture alpha by vertex colour 0 alpha for it, and the material takes
    // its alpha state (test and blend) from the instance blend ext.
    bool vertexAlphaModulate = false;
    // Opacity is the vertex-colour alpha alone, the texture's alpha ignored
    // ([Terrain] LayerMode=1 overlay layers: alpha = the layer's blend weight;
    // a landscape diffuse's alpha is not coverage). Needs alphaBlendEnabled.
    bool vertexAlphaOnly = false;
    // Instance category IGNORE_OPACITY_MICROMAP: the runtime builds no OMM
    // (an OMM is baked from the texture, not from a vertex-alpha opacity).
    bool ignoreOpacityMicromap = false;
    // Texture address mode per axis, from the material's eTextureClampMode
    // (BSLightingShaderMaterialBase +0x70, set from the BGSM tile flags):
    // true = wrap, false = clamp to edge. [Materials] HonorTextureClamp.
    bool wrapU = true;
    bool wrapV = true;

    // 1st-person viewmodel tag (2026-07-18, set by lighting_static when the
    // geometry descends from PlayerCharacter::firstPersonSkeleton). The 1P
    // graph lives in a SYNTHETIC origin-local space (player-at-origin, world-
    // aligned axes; diag-proven: body z~3, Pip-Boy z~89, weapon z~100 while
    // the player stood at (-79683,90060,7827)); submitting its transforms
    // raw renders the arms at the map origin -- the "viewmodels invisible"
    // bug. OnFrame maps the space into the render world per frame by adding
    // delta = realCameraPos - camBoneSyntheticPos (SemanticCapture::
    // GetViewModelAnchor) to the instance transform (rigid parts) or the
    // bone translations (skinned parts), and hides these instances entirely
    // while the engine has the 1P root app-culled (3rd person, menus).
    bool isViewModel = false;
    // First-person sight parts for [ViewModel] ReticleOnSight (lighting_static
    // sets them): a reticle (Effects::IsViewModelReticle) and a sight glass
    // or lens surface ("glass" or "lens" in the shape name).
    bool isSightReticle = false;
    bool isSightGlass = false;
    // View-angle falloff of a first-person effect shape (Effects::FxInfo::
    // falloff: start, stop cosines, start and stop opacity). OnFrame hides
    // the shape where the falloff makes it transparent.
    bool  hasFalloff = false;
    float falloff[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    // A world effect shell with that falloff ([Effects] FalloffShells):
    // OnFrame fades each vertex by it every frame (falloff holds the values).
    bool  falloffPerVertex = false;
    // A world effect mesh whose shader property has controllers (colour,
    // emissive multiple, alpha, UV offset and scale animate; [Effects]
    // LiveEffectMeshes). OnFrame rewrites its vertex colour, alpha and UVs
    // from the engine's live values every frame, as for falloffPerVertex.
    // fxUvScale / fxUvOffset are the material's values the vertex UVs were
    // built with; fxColor / fxScale the base colour and scale at submit.
    // fxLiveColor: the base colour rides in the vertex colour (the diffuse
    // is not tinted), so it can follow the colour controller.
    bool  fxLive = false;
    bool  fxLiveColor = false;
    float fxUvScale[2]  = { 1.0f, 1.0f };
    float fxUvOffset[2] = { 0.0f, 0.0f };
    float fxColor[3]    = { 1.0f, 1.0f, 1.0f };
    float fxScale       = 1.0f;

    // Rigid part attached to an actor's skeleton or the 1st-person root
    // (2026-09-23 animation sync; lighting_static sets it). Its live pose is
    // re-read every Tick alongside the bones ([Skinning]
    // SyncRigidAttachments), so OnFrame applies it without the pose deadband.
    bool isActorAttached = false;

    // worldTransform is a composition (merge-instanced record o leaf), not the
    // leaf shape's own world transform. The fire hook's live pose for the
    // drawable key is the bare leaf transform, so OnFrame must not apply it.
    bool composedTransform = false;

    // Mesh-sharing scope for GPU instancing. 0 = share with any drawable of
    // identical content. Non-zero = share only with drawables of the same
    // scope (a merged shape's base hash when [Precombines]
    // MergeShareSubMeshes is off).
    uint64_t shareScope = 0;

    // Sub-mesh or record of a merged / precombined shape (the segment
    // expansion path in lighting_static). [Materials] PerInstanceMaterial
    // keeps these on the (geometry, material) mesh key: kit-piece sharing
    // across buildings is the prime suspect for scattered downtown buildings.
    bool isMergedShape = false;

    // Two-sided tag (set by lighting_static resolver from BSShaderProperty
    // flag bit 36, kTwoSided per CommonLibF4; sanity-anchored by kOwnEmit=22
    // and kDecal=26 which match our confirmed bits). Drives per-instance
    // doubleSided at DrawInstance time so ray traversal keeps backface
    // culling on ordinary opaque geometry -- the previous hardcoded
    // doubleSided=1 paid any-hit/backface cost on every wall and rock.
    bool isTwoSided = false;

    // Worldspace LOD chunk metadata (2026-04-28). When isLODChunk is true,
    // OnFrame applies a spatial filter: skip drawing if the player's world
    // position is INSIDE the chunk's coverage area (the in-cell static refs
    // are already rendering that region with full detail). chunkOriginXY
    // is the chunk's pivot in raw Beth coords; chunkExtent is its side
    // length in Beth units. Set by the resolver from the parent NiNode chain
    // (parent1.name == "chunk" with parent2.name == "4|8|16|32" for terrain
    // LOD; parent2.name == "obj" for object LOD).
    bool  isLODChunk    = false;
    float chunkOriginX  = 0.0f;
    float chunkOriginY  = 0.0f;
    float chunkExtent   = 0.0f;

    // Water tag (2026-04-29). When true, SubmitDrawable builds the material
    // with MaterialInfoTranslucentEXT instead of MaterialInfoOpaqueEXT, so
    // the path tracer treats the surface as a refractive medium (Fresnel
    // reflections + transmittance through to whatever's below). Set only by
    // the water resolver; the renderer is otherwise shader-agnostic.
    // waterTransmittance{R,G,B} are made from BSWaterShaderMaterial's
    // shallow/deep colours and fog depth at extraction time
    // (Resolvers::Water::ComputeWaterMedium) and become the
    // transmittanceColor of the translucent material, so each water type's
    // own tint and depth come through from the .esm.
    bool  isWater              = false;
    float waterTransmittanceR  = 0.0f;
    float waterTransmittanceG  = 0.0f;
    float waterTransmittanceB  = 0.0f;
    // Distance (game units) after which waterTransmittance{R,G,B} is left;
    // from the water type's fog depth ([Water] Clarity, water_medium.h).
    float waterMeasurementDistance = 500.0f;
    // [Water] CalmWaves: the normal texture is the plugin's own wave field (resolvers/wave_field.h).
    bool  waterCalm            = false;

    // Glass tag ([Materials] TranslucentGlass, glass.h). Set by the lighting
    // resolver for effect-shader glass, whose blend and test are cleared.
    // SubmitDrawable builds a thin-walled MaterialInfoTranslucentEXT with
    // this transmittance (gamma) and refractive index.
    bool  isGlass                 = false;
    float glassTransmittance[3]   = { 1.0f, 1.0f, 1.0f };
    float glassIor                = 1.5f;
    // Dirty window glass ([Lights] WindowGlassDirt): the diffuse is the
    // transmittance texture, and the diffuse may emit as the glass's haze.
    bool  glassDirt               = false;
    // Its dirt alpha's scale ([Glass] DirtStrength, TextureAlphaScale::DirtAlphaScale).
    float glassDirtAlphaScale     = 1.0f;
    // [Materials] WetFilmOverlays: a water film over a surface, sent as clear thin glass.
    bool  isWetFilm               = false;

    // Metal conversion (2026-07-02, take 2). FO4 authors metal albedo near-
    // black and builds the metallic look from kSpecularColor/
    // fSpecularColorScale + an environment map -- a pipeline the path tracer
    // doesn't replicate, so untreated kType_Envmap materials (power-armor
    // stands, picket-fence LODs, street lamps) render as black dielectric
    // voids. The lighting resolver classifies kType_Envmap materials and
    // sets:
    //   metallicConstant          > 0 -> SubmitDrawable writes it into the
    //                                    opaque material (else default 0)
    //   roughnessConstantOverride >= 0 -> derived from the material's scalar
    //                                    fSmoothness (else default 0.8)
    // The diffuse itself gets a hue-preserving luminance floor at texture-
    // extraction time; see ExtractMaterialTexture's albedoLumFloor param.
    float metallicConstant          = 0.0f;
    float roughnessConstantOverride = -1.0f;
    // roughnessTextureHash is a raw _s map (TexturePostProcess::SpecGlossRaw):
    // the material chains remixapi_MaterialInfoOpaqueSpecGlossEXT, and
    // roughnessMapFloor (0..255) becomes the decoded-roughness floor.
    bool    roughnessIsSpecGloss    = false;
    uint8_t roughnessMapFloor       = 0;
    // Spec/gloss revision 2 ([Materials] SpecAwareRoughness with a runtime
    // reporting version >= 2): chains remixapi_MaterialInfoOpaqueSpecRoughnessEXT.
    // roughness = max(1 - G * gloss, floor, saturate(max - slope * R)).
    bool  specRoughActive = false;
    float specRoughGloss  = 1.0f;
    float specRoughMax    = 0.0f;
    float specRoughSlope  = 0.0f;
    float specRoughExponent = 1.0f;  // smoothness = saturate(G x gloss)^exponent
    // Per-pixel metalness from the _s red channel (specMetalStrength 0 = off).
    // Tint is the gamma specular colour (0 = keep albedo on metal texels).
    float specMetalStrength = 0.0f;
    float specMetalLow      = 0.33f;
    float specMetalHigh     = 0.67f;
    float specMetalAlbedoLumMax = 1.0f;
    float specMetalTint[3]  = { 0.0f, 0.0f, 0.0f };
    // Skin/hair tint carried by the material instead of baked into the
    // diffuse ([Materials] GpuTint): 0xRRGGBB gamma multiplier the runtime
    // applies to the sampled albedo (remixapi_MaterialInfoOpaqueAlbedoTintEXT).
    // 0xFFFFFF = none (the diffuse is untinted or carries a CPU-baked tint).
    uint32_t albedoTintRGB  = 0xFFFFFFu;
    // Factor on albedoTintRGB's channels (gamma space, may exceed 1): the
    // skin-tint gain ([Materials] SkinTintGain) as gain^(1/2.2). 1 = none.
    float    albedoTintGain = 1.0f;
    // Dielectric F0 (linear RGB) from the material's specular colour and
    // level ([Materials] DielectricSpecular); the runtime multiplies it by the
    // _s red channel. All 0 = Remix's standard 0.04.
    float    dielectricF0[3] = { 0.0f, 0.0f, 0.0f };
    // The game draws this material's specular as light highlights only (no
    // environment map): the runtime keeps sampled reflections at 0.04.
    bool     dielectricDirectOnly = false;
    // Specular occlusion constant ([Materials] SpecularOcclusion, per class):
    // the share of open directions above the surface. 1 = none, not sent.
    float    specularOcclusion = 1.0f;
    // Light that comes through a leaf, as a share of what the side facing the
    // light reflects ([Foliage] LeafLight, LeafTransmission). 0 = none.
    float    leafTransmission = 0.0f;
    // TEST ONLY (BSDF smoothness fallback, never committed): the lighting material's scalars as the
    // engine holds them, for FO4TEST_OPENPBR_SMOOTH_FALLBACK. smoothness < 0 = no lighting material.
    float    testSmoothness = -1.0f;   // fSmoothness (gloss multiplier over _s green)
    float    testSpecLevel  = 0.0f;    // fSpecularColorScale x max(kSpecularColor)
    bool     testSpecFlag   = false;   // SLSF1 bit 0 (Specular)
    bool     testEnvmap     = false;   // BSLightingShaderMaterialEnvmap (FO4's shiny-metal class)

    // Material table ([Materials] MaterialTable, material_layers.h): the
    // OpenPBR opt-in and the class values (coat, fuzz, ...) the lighting
    // resolver picked. Inactive = no OpenPBR struct, material key unchanged.
    MaterialTable::Layers layers;
    // Character skin tier ([Skin], 2026-09-26): which calibrated subsurface
    // profile the material gets (see the research notes). Set by the
    // lighting resolver whether or not [Skin] Enabled is on; the renderer only
    // acts on it while it is (so it never changes a material key by itself).
    // 0 none, 1 skin, 2 interior flesh (mouth/teeth/tongue), 3 eyeball,
    // 4 cornea (the EyesHumanWet shell, thin-walled translucent).
    uint8_t skinTier = 0;  // kSkinTier_*

    // Skinned mesh (2026-07-08). When hasSkinning is true:
    //   - blendWeights/blendIndices are 4-per-vertex remixapi skinning
    //     streams (see ParsedGeometry); SubmitDrawable fills
    //     remixapi_MeshInfoSkinning and the runtime GPU-skins the mesh in
    //     OBJECT space at BLAS build (re-skinned when the per-instance bone
    //     set changes, keyed by boneHash).
    //   - worldTransform is the bare Beth->Remix mirror P: bone matrices
    //     (queued per frame by SkinnedMeshes::UpdateAndQueue) produce Beth
    //     WORLD coordinates, so the instance transform carries only the
    //     mirror -- which also makes the runtime's facing flip fire, same
    //     mechanism as the BatchedMirrorBase fix.
    //   - the mesh cache key is the drawable hash (no cross-drawable mesh
    //     sharing): each actor's BLAS must re-skin against its own bones.
    bool hasSkinning = false;
    uint32_t boneCount = 0;
    std::vector<float>    blendWeights;
    std::vector<uint32_t> blendIndices;

    // Engine index-buffer identity for the occlusion signal (2026-07-21).
    // 0 = no key captured (merge-baked meshes, water, fallbacks) -> the
    // drawable is EXEMPT from occlusion culling. See DrawCapture::EngineIbKey.
    uint64_t engineIbPtr    = 0;
    uint32_t engineIbOffset = 0;

    // The game rewrites this mesh's positions while it is shown: a face
    // (BSDynamicTriShape). The renderer keeps a copy of it, so that new
    // positions can be sent alone.
    bool gameMovesVertices = false;

    // Same drawable and textures, different triangles: an object-LOD block
    // or terrain chunk rebuilt for a changed set of hidden cells. The
    // renderer's idempotent re-submit check compares textures only, so
    // without this the rebuilt mesh was dropped and the block stayed as
    // first submitted (LOD through full-detail walls, 2026-09-26 run43).
    bool geometryChanged = false;
    uint64_t skinGeometrySig = 0;  // ParsedGeometry::skinGeometrySig

    // Rebuilt for a material re-resolve (host-settings "Re-resolve
    // materials", daylight-dependent effects): replace the live drawable in
    // place even when its textures are the same, so the material built from
    // the current settings is the one drawn. Stamped by QueueDrawable inside
    // RemixRenderer::ForceReplaceScope; the resolvers never set it.
    bool forceReplace = false;

    // Extra placements of the same mesh ([Grass] ExpandInstances): Remix
    // row-major 3x4 transforms drawn together with worldTransform as one
    // GPU-instanced draw. Engine grass is one model plus thousands of
    // placements; one drawable with a transform list avoids a drawable (and
    // a mesh copy) per tuft. Shared so the queue/drawable copies are cheap.
    std::shared_ptr<const std::vector<std::array<float, 12>>> extraInstances;

    // v-next mesh path: the engine records `vertices` were decoded from.
    // vertices[i] is the decode of engine vertex engineRemap[i], or of vertex
    // i when engineRemap is empty. engineVertexHash is
    // RemixRenderer::VertexContentHash(vertices) when the source was attached;
    // any later change to `vertices` makes the submit hash differ, and the
    // mesh then takes the CreateMesh path. Index changes need no tracking: the
    // submit maps `indices` through engineRemap as they are then.
    std::shared_ptr<const EngineVertexSource> engineSource;
    std::vector<uint32_t> engineRemap;
    uint64_t engineVertexHash = 0;

    // [Materials] PaletteRowsPerPart: parts of the mesh that show another palette
    // row (palette_row_groups.h). One entry per triangle of `indices`: 0 = the
    // mesh's own material, k = the same material with the textures of
    // rowParts[k - 1]. Both empty for a mesh with one row. The submit sends each
    // part as a surface of the one mesh, so poses, bones, visibility and
    // replacements still work on the whole object.
    struct RowPart {
        uint64_t diffuseTextureHash   = 0;
        uint64_t roughnessTextureHash = 0;
    };
    std::vector<uint8_t> trianglePart;
    std::vector<RowPart> rowParts;
};

struct CellInfo {
    uintptr_t cellPtr;
    uint32_t formID;
};

// ---------------------------------------------------------------------------
// Texture post-processing modes (shared between bs_extraction and skinning)
// ---------------------------------------------------------------------------
// Texture post-processing modes applied during ExtractMaterialTexture.
//
// - None: pass-through, preserve source format (BC1/BC3/BC7 stay compressed,
//   RGBA8 stays uncompressed). Used for plain diffuse textures.
//
// - InvertRGB: _s map -> roughness map. FO4 _s maps hold the specular level
//   in R and gloss (smoothness) in G for every format; the output is
//   roughness = 255 - G in R, G and B (alpha kept). BC4 sources read G = 0
//   (what sampling a BC4 view returns). [Materials] SpecMapLegacyChannels
//   restores the old choice (BC5: 255 - G; others: every channel inverted,
//   so Remix read 1 - specular). Used for the spSmoothnessSpecMaskTexture
//   slot when the runtime cannot decode spec/gloss maps itself.
//
// - SpecGlossRaw: the _s map exactly as authored (R = spec, G = gloss) for a
//   material that declares it spec/gloss (remixapi_MaterialInfoOpaqueSpec-
//   GlossEXT); the runtime decodes it. BC1/BC3/BC5/BC7/RGBA stay compressed /
//   untouched; sRGB tags are dropped (the bytes are data, as the GPU import
//   path's UNORM view reads them); BC4 becomes RGBA8 (R, 0, 0).
//
// - Octahedral: tangent-space normal -> hemispherical octahedral encoding.
//   Decompresses BC1/BC3/BC5 to RGBA8 first; BC7/other passes through.
//   Used for the spNormalTexture slot.
//
// - DiffuseAlphaFromLuminance: ONLY for BC1 source format -- decompress to
//   RGBA8 and synthesize alpha = max(R, G, B) so the cutout regions of an
//   atlas (near-black RGB) become transparent. Bethesda's LOD foliage
//   atlases (e.g. Commonwealth.Objects.DDS) are stored as BC1 with no
//   alpha channel; vanilla DX11's rasterizer hides this because cutout
//   regions render as dark blobs that blend into the distance, but Remix's
//   path tracer applies our converted-from-smoothness roughness map at
//   those pixels and produces mirror-reflective rectangles where vanilla
//   showed dark. Synthesizing alpha from luminance gives the path tracer a
//   real alpha channel to test against.
//   A BC1 texture with transparent (punch-through) texels keeps its decoded
//   1-bit alpha instead, as the game's alpha test sees it.
//   Non-BC1 inputs (BC3/BC7/RGBA8) are passed through unchanged because
//   they already have a usable alpha channel. Used for diffuse on
//   alpha-tested or alpha-blended LOD geometry (UsesLuminanceAlpha) and
//   effects.
// (See full comment block above.)
//
// - DiffuseBC1Alpha: the alpha the game samples. A BC1 texture with
//   transparent texels is decompressed to RGBA8 so its 1-bit cutout
//   survives (BC1 uploads as BC1_RGB, which has no alpha); any other BC1
//   texture passes through with alpha = 1, and other formats pass through
//   with their authored alpha. Used for diffuse on alpha-tested or alpha-
//   blended geometry that is not LOD.
//
// - DiffuseAlphaFromLuminanceForceBC3: like DiffuseAlphaFromLuminance but
//   also overrides BC3.a on BC3 inputs. Used for decal-tagged surfaces
//   specifically, where BGS sometimes packs non-cutout data in the BC3
//   alpha channel so the authored alpha doesn't behave as a clean mask.
// ForceRGBA8 (2026-07-06 black-merge experiment): decompress BC1/BC3 (incl.
// SRGB) to RGBA8 with authored alpha preserved and no other change. Used to
// discriminate "raw BC upload renders black on merge shapes" from
// material/batching causes.
enum class TexturePostProcess { None, InvertRGB, Octahedral, DiffuseAlphaFromLuminance, DiffuseAlphaFromLuminanceForceBC3, ForceRGBA8, SpecGlossRaw, DiffuseBC1Alpha, DiffuseDirtAlpha };
// DiffuseDirtAlpha: dirty glass's diffuse with its alpha scaled by the
// caller's dirtAlphaScale (alpha' = min(1, alpha * scale); [Glass]
// DirtStrength, TextureAlphaScale::DirtAlphaScale). Its own cache key per
// scale; at scale 1 it is the plain diffuse (None).

// True when any BC1 block of `bytes` decodes a transparent texel (index 3 of
// a three-colour block): the texture carries a 1-bit cutout.
bool Bc1HasTransparentTexels(const uint8_t* blocks, size_t bytes);

// True when an alpha-tested or alpha-blended diffuse takes luminance alpha
// (DiffuseAlphaFromLuminance): LOD geometry, or a diffuse from the LOD
// texture folders (textures\lod\..., terrain\<worldspace>\objects\...).
// Object LOD atlases are BC1 without alpha, and luminance gives their dark
// background a cutout. Every other diffuse takes DiffuseBC1Alpha.
bool UsesLuminanceAlpha(bool isLodGeometry, const char* diffuseName);

// ---------------------------------------------------------------------------
// Common vertex/index extraction result -- shared between static and skinned paths
// ---------------------------------------------------------------------------
struct ParsedGeometry {
    std::vector<remixapi_HardcodedVertex> vertices;
    std::vector<uint32_t> indices;
    uint64_t vertexDesc;
    uint16_t vertexSize;
    // Owned copy of the raw vertex buffer bytes; vbData points at
    // vbBytes.data() (2026-07-21 async parse: consumers -- palette
    // histogram, detail diagnostics -- used to read the LIVE engine VB
    // through this pointer; with the parse snapshotted the copy is what's
    // coherent with the parsed vertices, and reading it can't race engine
    // frees). vbCount is the vertex count the copy was sized for -- index
    // with it, never with the live shape's numVertices.
    std::vector<uint8_t> vbBytes;
    // vbBytes.data(), or engineSource->bytes.data() when engineSource is set.
    // Read only.
    uint8_t* vbData;
    uint32_t vbCount = 0;
    bool isDynamic;

    // Skinning attributes (filled only when parseSkinning is requested AND
    // the shape's vertexDesc has kFlag_Skinned AND the skinning attribute
    // fits the stride). 4 entries per vertex, remixapi layout.
    //
    // VB layout (RenderDoc-confirmed 2026-07-08 + F4SE VertexDesc bitfield:
    // skinning attribute is desc nibble 7): 4x float16 weights followed by
    // 4x uint8 bone indices. The engine's vertex shader uses weights .xyz
    // and reconstructs the 4th as 1-(x+y+z) -- we replicate that instead of
    // trusting the 4th stored half.
    bool hasSkinning = false;
    std::vector<float>    blendWeights;   // numVertices * 4
    std::vector<uint32_t> blendIndices;   // numVertices * 4 (u8 widened)

    // Engine index-buffer identity for the occlusion signal (2026-07-21):
    // (D3D11 IB pointer, byte offset) the engine binds to draw this shape.
    // Carried snapshot -> parsed -> ExtractedMesh -> DrawableInstance.
    uint64_t engineIbPtr    = 0;
    uint32_t engineIbOffset = 0;

    // SkinGeometrySignature when the vertices were copied.
    uint64_t skinGeometrySig = 0;

    // The engine records and layout for the v-next mesh path, or null (the
    // layout needs the CPU decode, or the runtime has no v-next meshes). When
    // set, it holds the vertex bytes and vbBytes is empty; vbData points into
    // engineSource->bytes.
    std::shared_ptr<const EngineVertexSource> engineSource;
};

// Forward declarations for F4SE types used in shared function signatures
class BSTriShape;
class BSGeometry;
class BSLightingShaderMaterialBase;
class BSEffectShaderMaterial;
class NiTexture;

namespace BsExtraction {
    // Returns the player's current parent cell pointer, or 0 if unavailable.
    // Cheap enough to call every frame for cell-change detection.
    uintptr_t GetPlayerCellPtr();

    // Which world the player is in: the worldspace (TESWorldSpace*) of an exterior cell, the cell itself for
    // an interior (every interior is its own world, at coordinates unrelated to any other). 0 when the player
    // or its cell is unavailable. Cheap; for world-change detection.
    uintptr_t GetPlayerWorldIdentity();

    // Whether the player's cell is an interior: 1 interior, 0 exterior, -1 when the player or its cell is
    // unavailable (main menu, mid-load). Cheap.
    int GetPlayerInteriorState();

    // Whether the game shows the sky in the player's cell (the cell's Show Sky flag, set in 83 of the 1195
    // vanilla interiors): 1 yes, 0 no, -1 when the player or its cell is unavailable. Cheap.
    int GetPlayerCellShowsSky();

    // PlayerCharacter* (0 if unavailable, e.g. main menu).
    uintptr_t GetPlayerRefPtr();

    // Reads the player's world position (TESObjectREFR::pos at +0xD0).
    // Outputs are left unchanged (default 0) when player is unavailable.
    void GetPlayerPosition(float& outX, float& outY, float& outZ);

    // Returns PlayerCharacter::firstPersonSkeleton (+0xB78, STATIC_ASSERT-
    // anchored by playerEquipData/tints asserts in F4SE GameReferences.h),
    // or 0 when the player singleton is absent. The root NiNode of the
    // 1st-person scene graph (arms / weapon / Pip-Boy).
    uintptr_t GetPlayerFirstPersonRootPtr();

    // Lightweight check: player exists, parentCell loaded, cell has objects,
    // and player's 3D root node is present.  Cheap enough to call every frame.
    bool IsPlayerCellReady();

    // Returns all cells currently loaded by the engine (from DataHandler::cellList).
    std::vector<CellInfo> GetLoadedCells();

    // Extract all placed LIGH-reference lights from the given cell.
    // Game thread only (raw reads of the cell's object list).
    std::vector<ExtractedLight> ExtractCellLights(uintptr_t cellPtr);

    // Append the lights the engine renders that no LIGH reference in `io`
    // accounts for (ShadowSceneNode light lists; [Lights] EngineLightList).
    void AppendEngineListLights(std::vector<ExtractedLight>& io);

    // [Lights] FollowMovingLights: take / drop one reference on every live
    // NiLight a snapshot positions from, and re-read their world translate
    // (and spot direction) between full polls. Game thread only.
    void HoldLightRefs(std::vector<ExtractedLight>& lights);
    void ReleaseLightRefs(std::vector<ExtractedLight>& lights);
    // Also ([Lights] EngineListSanity) ignores a re-read position farther
    // than EngineListMaxDistance from the player, and for engine-list lights
    // re-reads the dimmer: suppresses a light the engine switched off and
    // takes a fade change beyond FollowFadeRatio. Placed lights take the
    // game's flicker ([Lights] Flicker). moved gets a copy of each light that
    // moved, turned or changed its brightness; true: a light went on or off, so
    // the whole snapshot has to be sent.
    bool RefreshLiveLightPositions(std::vector<ExtractedLight>& lights, float minMove,
                                   std::vector<ExtractedLight>* moved);

    // [Lights] TransientLights: between full polls, brings a held snapshot
    // in line with the engine's light list. An engine-list light the engine
    // removed leaves it (its reference released); a light new to the list
    // that a full poll would send joins it with a reference held. Lights of
    // the last poll's LIGH references are left to the poll. Game thread
    // only; needs held references (FollowIntervalFrames > 0). Returns true
    // when the snapshot changed.
    bool UpdateEngineListLights(std::vector<ExtractedLight>& held);

    // [Lights] "Dump lights" action (host settings): the next poll logs every
    // light of its snapshot within 8192 units of the player, nearest first --
    // source, reference / NiLight, parent chain, position, radius, fade.
    void RequestLightDump();
    bool TakeLightDumpRequest();
    void DumpLights(const std::vector<ExtractedLight>& lights);

    // Drop the internal texture cache (call on cell change if desired).
    void ClearTextureCache();

    // Join the async texture-conversion worker threads (see
    // ExtractMaterialTexture's decode pipeline). Queued jobs are dropped.
    // Call once at plugin shutdown; safe to call when no worker ever started.
    void StopTextureConversionWorkers();

    // Age-sweep completed async decodes nobody consumed (drawable evicted
    // mid-decode, resolution fold changed the hash). Called from the Tick
    // sweep cadence: enqueue-time sweeping alone leaves orphans pinned
    // (~22 MiB each, outside every budget) once a streaming burst ends.
    void SweepTextureQueues();

    // GPU readback fence (game thread only). D3D11 Map with DO_NOT_WAIT is
    // NOT non-blocking under DXVK: when the GPU has not started on the
    // resource yet -- including when the command-stream thread has not even
    // executed the copy -- it synchronizes with that thread first, and the
    // stream also carries the Remix frame, so a readback poll could hold the
    // game thread for a whole Remix frame. Readbacks take a ticket when they
    // queue their copies and Map only once an event query issued after those
    // copies has signaled. The resolve loop issues the fence once per tick.
    uint64_t ReadbackFenceTicket(ID3D11Device* device);
    bool     ReadbackFenceReached(ID3D11Device* device, uint64_t ticket);
    void     FlushReadbackFence(ID3D11Device* device);

    // --- Shared helper functions (used by both bs_extraction.cpp and skinning.cpp) ---

    // Parse vertices and indices from a BSTriShape. Returns false if the shape
    // should be skipped (effect shader, missing data, NaN positions, bad indices).
    // applyVertexColors: whether the mesh's vertex-color stream (if present)
    // is baked into the output vertices. Callers should pass the shader
    // property's SLSF2_Vertex_Colors bit (merged flag bit 37) -- FO4 meshes
    // often carry painted vertex colors (AO/blend masks, frequently
    // near-black) that the vanilla shader IGNORES unless that flag is set;
    // baking them unconditionally rendered whole objects black. When false
    // (or when the mesh has no color stream), vertices get 0xFFFFFFFF.
    bool ParseShapeGeometry(BSTriShape* shape, ParsedGeometry& out, bool logRejections = true,
                            bool applyVertexColors = true, bool parseSkinning = false);

    // ParseShapeGeometry for any shader (effect shaders included), without
    // vertex colors, skinning attributes or rejection logs: the positions,
    // UVs and triangles of a menu screen shape (MenuScreenProjector).
    bool ParseScreenShapeGeometry(BSTriShape* shape, ParsedGeometry& out);

    // Tells whether a skinned shape still has the vertices it was read with. Mods that shape bodies give the living
    // shape other vertex data, or write over it. Made from the data's addresses and a sample of the positions.
    // 0 = not skinned, a face, or not readable now. Guarded, game thread.
    uint64_t SkinGeometrySignature(const BSTriShape* shape);

    // ---- Async mesh parse (2026-07-21) ----
    // Off-threads the per-vertex decode of ParseShapeGeometry: the first
    // call snapshots the engine-side VB/IB bytes on the GAME thread (bounded
    // memcpy under the resolver's SEH frame) and enqueues the decode on the
    // mesh worker pool; later calls rendezvous the finished ParsedGeometry
    // by `key` (the drawable's PassKey). kPending maps onto the resolver's
    // kPendingDefer fast-poll exactly like an in-flight texture decode.
    // kFailed covers both snapshot-gate failures (same set of bails as the
    // sync parse) and decode rejections (NaN positions, bad indices) --
    // callers treat it exactly like ParseShapeGeometry returning false.
    enum class MeshParseStatus { kReady, kPending, kFailed };
    MeshParseStatus ParseShapeGeometryAsync(BSTriShape* shape, uint64_t key,
                                            ParsedGeometry& out,
                                            bool logRejections = true,
                                            bool applyVertexColors = true,
                                            bool parseSkinning = false);

    // Generic mesh worker pool (shared by the async parse above and the
    // merge-chunk bake in lighting_static). Jobs must carry copies/moves of
    // everything they touch -- NO engine pointers, no game-thread caches.
    // EnqueueMeshWork returns false when the queue is saturated or the pool
    // is stopped (caller keeps reporting pending and retries later);
    // MeshWorkQueueSaturated lets callers skip building an expensive job
    // when it would only be dropped. StopMeshWorkers joins at shutdown.
    bool EnqueueMeshWork(std::function<void()> job);
    bool MeshWorkQueueSaturated();
    void StopMeshWorkers();

    // Drop completed-but-unconsumed async parses and bump the parse
    // generation so in-flight jobs from the outgoing world can't be
    // consumed after a world swap (PassKeys are pointer-derived and the
    // destination world recycles those addresses). Called from
    // ClearDrawableMap on PreLoadGame.
    void ResetMeshParseQueues();

    // Drop the async parse of one key: a finished result is discarded and an
    // in-flight one is not published. Called when a drawable entry is erased,
    // so a recycled key never consumes the geometry of the object it named
    // before.
    void ForgetMeshParse(uint64_t key);

    // Get the BSLightingShaderMaterialBase from a shape, or nullptr
    BSLightingShaderMaterialBase* GetLightingMaterial(BSTriShape* shape);

    // ---- Effect-shader light sources ([Emissive] EffectEmitters, 2026-09-24) ----
    // Is this BSEffectShaderProperty a light source worth path tracing as an
    // emissive surface? Rejects falloff (beams, glass rims), soft (mist,
    // fog cards), refraction, palette (fire/smoke), skinned, weak (max base
    // colour x base colour scale < EffectEmitterMinStrength) and sprite /
    // see-through textures ([Emissive] EffectEmitterSkipSprites). `full` adds the RTTI check that the material really is
    // a BSEffectShaderMaterial (the render-thread prefilter skips it).
    struct EffectEmitterInfo {
        BSEffectShaderMaterial* material = nullptr;
        NiTexture* texture   = nullptr;  // base texture; null = none / flat white utility
        float      color[3]  = {};       // kBaseColor rgb as authored (gamma)
        float      scale     = 0.0f;     // fBaseColorScale
        uint8_t    clampMode = 3;        // uTextureClampMode (3 = wrap both)
        uint64_t   propFlags = 0;
        const char* textureName = "";
        const char* reject   = nullptr;  // null = emitter
    };
    // shapeName (optional): the geometry name; with EffectEmitterSkipSprites
    // a shape named *window* / *beam* is left out (fake window light planes).
    bool ClassifyEffectEmitter(void* property, bool full, EffectEmitterInfo* out,
                               const char* shapeName = nullptr);

    // The positions of a face as they are now: x, y, z and one more number per
    // vertex, half floats (under 16 bytes a vertex) or floats. False when they
    // cannot be read whole (another shape by now, freed, resized meanwhile).
    // `bytes` keeps its memory from call to call.
    bool CopyLivePositions(void* geometry, std::vector<uint8_t>& bytes, uint32_t& vertexCount);

    // One number for those bytes, never 0.
    uint64_t LivePositionsNumber(const std::vector<uint8_t>& bytes);

    // True while the engine holds the shape's dynamic vertex lock
    // (BSDynamicTriShape::lock, +0x178 owner, +0x17C count): the buffer is
    // being written.
    bool DynamicVerticesLocked(void* geometry);

    // True when the snapshot is the head's neutral pose: the positions in its
    // BSFaceGenBaseMorphExtraData (+0x18 float3 array, +0x24 vertex count),
    // within the buffer's half-float precision. Each facial animation update
    // writes that pose into the live buffer, unlocks it, and only then adds
    // the expression and writes again. False when the shape has no such data.
    bool IsNeutralFacePose(void* geometry, const std::vector<uint8_t>& raw,
                           uint32_t numVertices);

    // x, y, z of every vertex out of such a copy, in the game's axes.
    bool UnpackLivePositions(const std::vector<uint8_t>& bytes, uint32_t vertexCount, std::vector<float>& xyz);

    // Current resident WIDTH (px) of a lighting material's diffuse D3D
    // texture, SEH-guarded (0 on null/fault/non-Texture2D). FO4 streams
    // textures in progressively, so the resource behind a material is whatever
    // mip level is currently resident -- often reduced when the object first
    // appears at distance. The Tick's re-capture-on-approach poll compares this
    // live width against the resolution captured at submit
    // (DrawableState::submittedDiffuseWidth) and re-resolves the drawable when
    // the engine has since streamed a sharper mip in, so the full-resolution
    // texture reaches Remix instead of the locked-in blurry first capture.
    uint32_t GetMaterialDiffuseResidentWidth(void* material);

    // InPlaceTextureUpgrade (redesign phase 3). True when GPU imports are
    // keyed by engine texture identity: the setting is on, the runtime
    // exports remixapi_ReplaceD3D11TextureEx, and no replace has failed.
    bool InPlaceTextureUpgradeActive();
    // [Materials] TextureStreamUpgrade, game thread, once per Tick. Round-robin
    // scan of every captured texture (CPU-decoded ones and engine-keyed GPU
    // imports) for a larger resource the engine streamed in behind it; upgrades
    // just that texture in its existing Remix handle within the per-frame
    // byte/time budget. Logs [TexUpgrade] stream counters.
    void TickTextureStreamUpgrades();
    // Game thread (Tick poll). For a submitted lighting material, checks its
    // diffuse / normal / smoothness textures: any GPU import whose NiTexture
    // now has a different D3D11 resource behind it (a streamed mip upgrade or
    // downgrade) is re-pointed in place on the Remix thread -- same handle,
    // same material. Returns true when the diffuse is such an import (so the
    // [TexUpgrade] re-resolve is unnecessary for it). maxReplaces bounds the
    // prepares this call may issue; *used is incremented per replace queued.
    bool RefreshImportedTextures(void* material, int maxReplaces, int* used);
    // Counts for the [TexUpgrade] in-place log line.
    void NoteTexUpgradeFallback();
    // Marks an imported diffuse whose alpha cuts or blends the surface, so
    // [Materials] KeepSharpCutouts keeps its sharpest version. Game thread.
    void NoteCutoutTexture(uint64_t textureHash);
    // Why a picture cannot be drawn: the game has nothing on the graphics card for it (its file is missing, or it is still
    // loading), or it is of a kind this plugin does not read. Fine says nothing about whether it converts well.
    enum class Picture : uint8_t { Fine, NotThere, Unreadable };
    Picture LookAtPicture(const NiTexture* tex);
    // Whether the game has a colour picture for this lighting material (BSLightingShaderMaterialBase) by now. Guarded.
    bool MaterialHasPicture(const void* material);
    void NoteInPlaceTextureResult(bool replaced, bool dropped, bool failed);
    void LogInPlaceTextureStats();
    // Statistics panel: the same counters (since startup).
    struct InPlaceTextureCounters {
        uint64_t queued = 0, replaced = 0, dropped = 0, failed = 0, fallbacks = 0;
    };
    InPlaceTextureCounters GetInPlaceTextureCounters();

    // Sample a grayscale-to-palette lookup texture (spLookupTexture) at
    // (u,v) in [0,1] -- u the tonal ramp, v the FINAL engine palette row
    // (caller computes GrayscaleToPaletteScale - 1 + vertex red;
    // see PaletteRowV and the palette branch in lighting_static.cpp). Returns
    // 0=ready (outRGB = 0xRRGGBB), 1=pending (async readback, retry next
    // tick like any not-yet-ready texture), 2=failed. The decoded LUT is
    // cached and shared with ExtractMaterialTexture's palette remap; a
    // ready (0) return guarantees the remap can find the decoded LUT.
    int SampleLookupColor(NiTexture* lut, ID3D11Device* device,
                          float u, float v, uint32_t& outRGB);

    // [Materials] PaletteGloss: the palette's alpha (how glossy each colour
    // is) at row v for every stored byte of the diffuse's green, as the
    // palette pixel shader multiplies it into the gloss. False when the
    // palette is not decoded yet or its alpha is 1 at that row. Game thread.
    bool PaletteGlossTable(NiTexture* lut, NiTexture* diffuse, float v, uint8_t out[256]);

    // [Effects] PaletteAlpha: an effect palette's alpha, LUT.a(u = texture
    // alpha, v = vertex alpha x material alpha), fitted as
    // ramp(u) x rowAlpha(v): ramp(u) = clamp((u - rampLow) / (rampHigh -
    // rampLow), 0, 1) goes into the texture alpha, rowAlpha (kRows samples at
    // v = (k + 0.5) / kRows) into the vertex alpha. ok = false when the
    // palette is not decoded yet, is opaque, or is not close to that shape
    // (rmsError above kMaxRmsError). Cached per palette. Game thread.
    struct PaletteAlphaFit {
        static constexpr int   kRows = 32;
        static constexpr float kMaxRmsError = 0.12f;
        bool  ok = false;
        float rampLow = 0.0f, rampHigh = 1.0f;
        float rowAlpha[kRows] = {};
        float rmsError = 0.0f;
    };
    bool FitPaletteAlpha(NiTexture* lut, PaletteAlphaFit& out);

    // The mean colour of palette row v over u (linear for an sRGB palette).
    // False when the palette is not decoded (SampleLookupColor). Game thread.
    bool PaletteRowMeanColor(NiTexture* lut, float v, float outRgb[3]);

    // Palette row v at kSamples even steps of u: the colour as baked (gamma)
    // and the palette's alpha. False when the palette is not decoded. Game thread.
    bool PaletteRowLook(NiTexture* lut, float v, PaletteRowGroups::RowLook& out);

    // One mip in any format the plugin decodes -> four bytes per texel (RGBA
    // or BGRA; green is always byte 1). BC5 gives red and green as stored.
    // False for another format. Any thread.
    bool DecodeToFourBytes(ExtractedTexture& mip);

    // Generic texture extraction from any NiTexture slot.
    //
    // minRoughness: when non-zero AND postProcess == InvertRGB, clamps the
    // resulting RGB channels (the roughness output) to >= this value. Used
    // for decal surfaces, where Bethesda's smoothness map is often set to
    // "very smooth" which after InvertRGB becomes roughness near 0 (mirror)
    // -- vanilla DX11 hides this with specular highlights, but the path
    // tracer treats it as a literal mirror. Clamping to ~30% roughness
    // keeps glossy variation while preventing decals from being more
    // reflective than a polished surface should be.
    // albedoLumFloor: when > 0, every pixel whose Rec.709 luminance is below
    // this 8-bit floor is lifted AFTER the postProcess stage -- dark pixels
    // are scaled up multiplicatively (hue preserved, capped at 6x, with a
    // neutral fill for the near-black tail), bright pixels are untouched.
    // Alpha is untouched (cutouts survive). Used by the metal conversion:
    // FO4 metal diffuse is authored near-black and Remix's metal BRDF takes
    // F0 from albedo, so black albedo means a black metal regardless of the
    // metallic constant. Unlike the reverted lift-toward-spec-tint, this
    // never drags hue toward white spec (the weapon-washing failure of
    // 506e5e7). BC inputs are decompressed to RGBA8 first; BC7/other pass
    // through unchanged. The floor is folded into the texture cache hash so
    // metal and non-metal users of one source texture get distinct variants.
    // tintRGB: 0xRRGGBB multiplier applied per-pixel AFTER the postProcess
    // stage (0xFFFFFF = no-op). Used for FO4's tint-material classes
    // (BSLightingShaderMaterialSkinTint / HairTint): their diffuse maps are
    // authored unpigmented (skin) or grayscale (hair) and the vanilla shader
    // multiplies kTintColor in at runtime -- without it NPCs render pale
    // with gray hair. The caller passes the tint gamma-compensated (see the
    // resolver); folded into the texture cache hash so differently-tinted
    // users of one source texture get distinct variants. BC inputs are
    // decompressed to RGBA8 first; BC7/other pass through unchanged.
    // paletteLut/paletteRowV (2026-07-09 grayscale-to-palette remap): when
    // paletteLut is non-null and SampleLookupColor has already decoded it,
    // the diffuse RGB is REPLACED per-pixel with the engine's palette fetch
    //   rgb = LUT(u = pow(diffuseLinear.g, 1/2.2), v = paletteRowV)
    // exactly like the game's palette lighting PS (a flat tint cannot
    // reproduce the ramp's dark->bright hue shift, e.g. rust->paint on
    // vehicles). Alpha untouched; composes at the tint slot (after the
    // alpha stage, before the luminance floor); tintRGB then acts only as
    // the fallback for undecodable (BC7) diffuses. paletteRowV is the FINAL
    // engine V (caller applies scale/pow). LUT name + quantized row are
    // folded into the cache hash so meshes sharing one grayscale source but
    // different palette rows get distinct variants.
    // outPending (2026-07-09): when non-null, set true iff the texture is
    // still IN FLIGHT in the async pipeline (GPU readback or worker decode)
    // -- i.e. a retry will eventually return a hash. A 0 return with
    // *outPending == false means the texture genuinely can't be extracted
    // (missing resource, unsupported format, failed conversion). Callers
    // that submit materials should retry while pending instead of shipping
    // a material without the slot: since decode moved off-thread the four
    // slots of one drawable complete at DIFFERENT ticks, and hash-0-means-
    // absent submitted objects permanently missing their normal/roughness.
    //
    // supplyPixels (2026-07-09): false = "probe" mode -- fill hashes, start
    // any not-yet-started readback/decode, consume finished decodes into the
    // internal cache, but NEVER add pixel buffers to newTextures. True =
    // full behavior (pixels re-supplied whenever the Remix-side handle is
    // missing). The resolver probes all slots first and only runs a
    // supplying pass on the attempt that actually submits. Supplied entries
    // are shared_ptr views of the cache's chains (see TextureSupply) --
    // supplying costs a refcount, not a ~22MB memcpy.
    // ---- Live render-target textures (2026-07-18 Pip-Boy screen) ----
    // ExtractMaterialTexture detects source resources with
    // D3D11_BIND_RENDER_TARGET (the engine composites UI/Scaleform content
    // into them at runtime -- Pip-Boy screen, scope displays) and folds a
    // global GENERATION counter into their hash, so bumping the generation
    // makes the next extraction a cache miss that re-captures the live
    // pixels. RT-backed textures bypass the disk cache and evict their
    // previous generation from the CPU cache. Game thread only.
    void BumpLiveTextureGeneration();
    // Sticky per-resolve flag: set whenever any ExtractMaterialTexture call
    // since the last Reset detected an RT-backed source. The resolver
    // resets before its extraction passes and checks after, tagging the
    // drawable for the Tick's shadow-refresh poll.
    void ResetLiveRTFlag();
    bool LastExtractionSawLiveRT();
    // Overlay-compositor exclusion: true if this ID3D11Texture2D pointer was
    // ever seen as an RT-backed MATERIAL source (Pip-Boy screen, terminals).
    // Such Scaleform targets present on their mesh, so the screen-overlay
    // composite must skip them or the UI appears full-screen over the world
    // as well. Identity compare only -- callers pass unowned pointers.
    // Render/game thread only, like the rest of the live-RT state.
    bool IsLiveRTScreenSource(void* tex2d);
    // Dropped on load resets (engine recreates its RTs; a recycled pointer
    // must not exclude a legit full-screen layer). Re-learns on the next
    // extraction of each screen material.
    void ClearLiveRTScreenSources();

    // ---- Runtime-generated FaceGen textures ([Materials] FaceGenRuntimeTextures) ----
    // Hooks the engine's per-geometry face-customization finish (0x1406F3DF0,
    // called by BSFaceGenManager's finish 0x1406E00A0 once the composite has
    // rendered): after it the face material's FaceCustomization* textures
    // hold finished pixels. Hooked through HookChain. Safe to call twice.
    void InstallFaceGenRtHook(uintptr_t moduleBase);
    // Geometries whose face textures the engine finished since the last call
    // (any thread may have produced them). False when there are none.
    bool TakeFaceGenFinished(std::vector<void*>& out);

    uint64_t ExtractMaterialTexture(NiTexture* tex, const char* slotName,
                                    ID3D11Device* device,
                                    TextureSupply& newTextures,
                                    TexturePostProcess postProcess = TexturePostProcess::None,
                                    uint8_t minRoughness = 0,
                                    uint8_t albedoLumFloor = 0,
                                    uint32_t tintRGB = 0xFFFFFFu,
                                    NiTexture* paletteLut = nullptr,
                                    float paletteRowV = 0.0f,
                                    bool* outPending = nullptr,
                                    bool supplyPixels = true,
                                    bool paletteHairShade = false,
                                    uint32_t alphaRamp = 0,
                                    float dirtAlphaScale = 1.0f);
    // dirtAlphaScale (DiffuseDirtAlpha only): the dirt alpha's scale,
    // TextureAlphaScale::DirtAlphaScale. Kept in the cache key in 1/256 steps.
    // alphaRamp ([Effects] PaletteAlpha, TextureAlphaScale::PackRamp): the
    // texture alpha goes through clamp((a - low) / (high - low)). Only with a
    // palette (paletteLut); 0 = none. Not re-read by TextureStreamUpgrade.
    // paletteHairShade ([Materials] HairBlendShade): the blended hair
    // palette permutations scale the fetch by the linear gray,
    //   rgb = LUT(u, v) * 1.8 * diffuseLinear.g   (PS 0x04028003)
    // Only meaningful with paletteLut; folded into the cache hash.

    // Import a plugin-made D3D11 texture (the [Terrain] layer bake) into
    // Remix through the same GPU import path engine textures take. The
    // texture must be SHADER_RESOURCE-only, no misc flags. slotName and
    // postProcess pick the slot's view format and encoding exactly as for an
    // engine texture. Returns the texture hash, or 0 when the runtime cannot
    // import it (no D3D11 import, slot not importable). supplyPixels as for
    // ExtractMaterialTexture: false prepares, true hands the import to the
    // submit through newTextures.
    uint64_t ImportPluginTexture(ID3D11Texture2D* texture, const char* slotName,
                                 TexturePostProcess postProcess, uint8_t minRoughness,
                                 uint64_t hashSeed, bool supplyPixels,
                                 TextureSupply& newTextures);

    // True when `shape` is a BSMultiStreamInstanceTriShape (engine grass).
    // Its vertex descriptor's second nibble is the per-instance stream
    // stride (the draw binds it as stream 1: BSGraphics DrawInstanced
    // 0x141818CA0), not a dynamic-vertex size, so vertex attribute offsets
    // are not shifted by it.
    bool IsMultiStreamInstanceShape(const void* shape);

    // A roughness texture that was imported from the GPU still holds
    // smoothness; the runtime inverts it and applies this floor (0-255), which
    // the material passes as its roughnessConstant. False for CPU-converted
    // textures, whose floor is already baked into the pixels.
    bool GetImportedSmoothnessFloor(uint64_t textureHash, uint8_t* outFloor);

    // [Performance] VNextTextures fallback: the runtime refused a texture
    // kept as the engine stores it (ExtractedTexture::vnextAsIs). Its next
    // extraction drops the cached chain and decodes on the CPU; after 16
    // refusals the session stops keeping textures as stored. Any thread.
    void NoteVNextTextureFailed(uint64_t textureHash);
    // The UNORM twin of an sRGB ExtractedTexture::vkFormat (identity
    // otherwise), for an albedo upload, which is always UNORM.
    uint32_t UnormTextureVkFormat(uint32_t vkFormat);

    // Extract emissive data from a shape's shader property and material.
    // outPending / supplyPixels forward to the glow-map slot's
    // ExtractMaterialTexture call (see above).
    void ExtractEmissiveData(BSTriShape* shape, BSLightingShaderMaterialBase* lightingMat,
                             ID3D11Device* device, TextureSupply& newTextures,
                             uint64_t& outTexHash, float& outR, float& outG, float& outB, float& outIntensity,
                             bool* outPending = nullptr, bool supplyPixels = true);

    // Read alpha-test + alpha-blend state from the geometry's NiAlphaProperty
    // (effectState slot) and write it into mesh.alphaTest* / alphaBlend* fields.
    // Defaults: alphaTestEnabled=false, alphaTestType=7 (Always), alphaTestRef=128,
    // alphaBlendEnabled=false. Geo may be any BSGeometry-derived shape.
    void ExtractAlphaState(BSGeometry* geo, ExtractedMesh& mesh);
}
