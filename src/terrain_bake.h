#pragma once

// Terrain layer bake ([Terrain] BlendLayers, 2026-09-23).
//
// A full-detail landscape quadrant (BSLightingShaderMaterialLandscape,
// GetType() 0x13 in this build) is drawn by the engine with up to four
// texture layers blended per pixel by per-vertex weights. The landscape
// pixel shader (Shaders011.fxp, lighting technique 0x23 @0x737E74):
//   albedo = sum_k w_k * t(k)        (t0..t3, sRGB views -> linear)
//            * vertex colour
//   normal = sum_k w_k * n(t(4+k))   (xy stored, z = sqrt(1 - xy.xy))
//   _s     = sum_k w_k * t(8+k).rg
// with w = TEXCOORD7 = the vertex's landscape data, and one tiled UV for all
// layers (uv * texCoordScale + texCoordOffset). Layer 0 is the material's
// diffuse/normal/_s; layers 1..3 sit at material +0x110 / +0x128 / +0x140,
// count at +0x10C (BSLightingShader::SetupMaterial 0x1421FC630).
//
// A Remix material has one texture set, so the plugin used to submit the
// quadrant with only its first layer -- the "terrain texture blending is
// wrong on most terrain" report. This module renders the engine's blend into
// one albedo, one normal and one smoothness/spec texture per quadrant on the
// game's D3D11 device, using the engine's own texture views, the quadrant's
// own weights and tiled UVs. The quadrant is then drawn with a planar UV
// over the baked textures; they are imported into Remix without a CPU
// readback. The vertex colour stays on the mesh (the runtime applies it).
//
// Game thread only (the resolver's Tick). The D3D11 state the game left on
// the immediate context is preserved with SwapDeviceContextState.

#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>
#include <vector>

namespace TerrainBake {

constexpr uint32_t kMaxLayers = 4;

struct Layer {
    // Engine views (may be null for normal / smoothSpec; a null diffuse makes
    // the layer invalid). Not owned.
    ID3D11ShaderResourceView* diffuse    = nullptr;
    ID3D11ShaderResourceView* normal     = nullptr;
    ID3D11ShaderResourceView* smoothSpec = nullptr;
};

struct Vertex {
    float bake[2];               // 0..1 position in the baked texture
    float uv[2];                 // the quadrant's tiled texture coordinate
    float w[kMaxLayers];         // per-layer weight (the engine's, unnormalized)
};

struct Request {
    uint32_t size = 512;                   // baked texture edge
    std::vector<Vertex>   vertices;
    std::vector<uint32_t> indices;
    Layer    layers[kMaxLayers];
    uint32_t layerCount = 0;
    // Tangent-space re-mapping from the engine's UV frame to the bake's
    // planar frame: n_bake.xy = [m00 m01; m10 m11] * n_engine.xy.
    float    normalMap[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
    // _s red channel: the level of a layer without an _s map, and the lowest
    // level of the blend. 0 and 0 keep the plain blend.
    float    specMissingLevel = 0.0f;
    float    specFloor = 0.0f;
};

struct Result {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> albedo;    // R8G8B8A8_UNORM, gamma values
    Microsoft::WRL::ComPtr<ID3D11Texture2D> normal;    // R8G8B8A8_UNORM, tangent XYZ unsigned
    Microsoft::WRL::ComPtr<ID3D11Texture2D> smoothSpec;// R8G8B8A8_UNORM, _s blend (R spec, G gloss)
    uint32_t mipLevels = 0;
    uint64_t bytes = 0;                                // GPU bytes of the three images
};

// Renders the blend. False when the device cannot do it (compile failure,
// no SwapDeviceContextState, resource creation failure, or the session
// self-test found that the bake's draw does not reach the GPU); the caller
// then keeps the single-layer fallback.
bool Bake(ID3D11Device* device, const Request& req, Result& out);

// Session self-test of the bake draw. The albedo target is cleared with
// alpha 0 and the pixel shader writes alpha 1, so the 1x1 mip of a bake
// whose draw ran has alpha ~1 and one whose draw was dropped has alpha 0
// (the run-23 failure: the plugin's own raster suppression swallowed the
// draw and every bake came out as the flat clear colour). The first bake of
// the session reads that texel back asynchronously; PollSelfTest (game
// thread, cheap) finishes it. 0 = unknown, 1 = draws land, -1 = they do
// not (Bake then refuses, and the caller keeps layer 0).
int  SelfTestState();
void PollSelfTest(ID3D11Device* device);

// Release the cached shaders/states (device loss, shutdown). Game thread.
void Shutdown();

}  // namespace TerrainBake
