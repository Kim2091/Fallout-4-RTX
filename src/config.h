#pragma once

#include <cstdint>
#include <cstring>

// ---------------------------------------------------------------------------
// Half-float -> float conversion (shared across bs_extraction and skinning)
// ---------------------------------------------------------------------------
inline float HalfToFloat(uint16_t h) {
    uint32_t sign = (uint32_t)(h >> 15) << 31;
    uint32_t exp  = (h >> 10) & 0x1F;
    uint32_t mant = h & 0x3FF;

    uint32_t result;
    if (exp == 0) {
        if (mant == 0) {
            result = sign;
        } else {
            // Denormalized -> renormalize
            exp = 1;
            while (!(mant & 0x400)) { mant <<= 1; exp--; }
            mant &= 0x3FF;
            result = sign | ((exp + 112) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        result = sign | 0x7F800000 | (mant << 13); // Inf / NaN
    } else {
        result = sign | ((exp + 112) << 23) | (mant << 13);
    }

    float f;
    memcpy(&f, &result, 4);
    return f;
}

// ---------------------------------------------------------------------------
// FNV-1a hash utilities for stable, deterministic hashing
// ---------------------------------------------------------------------------
inline uint64_t FnvHash(const char* str) {
    uint64_t h = 0xCBF29CE484222325ULL;
    if (str) {
        for (; *str; ++str) {
            h ^= (uint8_t)*str;
            h *= 0x100000001B3ULL;
        }
    }
    return h;
}

inline uint64_t FnvHashCombine(uint64_t h, uint64_t val) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&val);
    for (int i = 0; i < 8; i++) {
        h ^= p[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

struct PluginConfig {
    // [Logging]
    bool logShapeInfo;       // Log shape name, vertex format, flags for every extracted shape
    bool logRejections;      // Log rejected meshes (NaN, extent, etc.)
    bool logTextures;        // Log extracted texture info
    bool logLights;          // Log extracted light info
    // Diagnostic for the missing main menu. While NO UI render target is
    // locked yet (the FO4 main menu, plus the brief pre-detection window of
    // each load), log every RT clear (real color/format/usage/size) and every
    // sole-bound RT on the hooked immediate context. The Scaleform overlay
    // fingerprint (transparent-black clear of a full-screen R8G8B8A8_UNORM
    // DEFAULT RT) matches NOTHING at the main menu -- this reveals what the
    // menu actually renders. Dedup'd + capped; silent once gameplay locks the
    // UI RT. Default false.
    bool logMainMenuRT;

    // [Logging] UiDrawCensus (2026-09-26, Pip-Boy cursor). When a
    // PipboyMenu/CursorMenu opens (and every ~30 s while the Pip-Boy stays
    // open) record two frames of every render target that got a clear or a
    // draw -- size, format, draws forwarded vs suppressed, backbuffer / UI
    // RT / UI layer flags -- plus the live 1P camera FOV, as [UICensus]
    // lines. Capped at 24 recorded frames per session. Default false.
    bool logUiDrawCensus;

    // [Lights]
    bool  lightsEnabled;     // Master toggle for all extracted lights
    float lightIntensity;    // Multiplier for light radiance (default 1.0)
    float lightRadius;       // Multiplier for light radius (default 1.0)
    float lightColorStrength;// 0 = white, 1 = full game color (default 1.0)
    // [Lights] LinearColor: take a light's colour (LIGH colour, NiLight
    // diffuse) to the power 2.2 as the engine's light shaders do. Default true.
    bool  lightsLinearColor;
    // In-place light updates via remixapi UpdateLightDefinition (2026-07-18,
    // BetaRT recipe). When a snapshot changes an existing light's derived
    // params (position from the REFR at poll time, radius/radiance after
    // config multipliers, spot shaping, near-camera flags), the definition is
    // updated on the SAME handle+hash so the runtime's persistent RTXDI
    // reservoirs survive (no re-seed boiling). Runtime without the entry
    // point (or a failed update) falls back to destroy+recreate. Off = the
    // legacy behavior: an existing hash keeps its creation-time params until
    // the light leaves the snapshot entirely.
    bool  lightsLiveUpdate;  // default true
    // Call DrawLightInstance for every light every frame. The fork runtime
    // registers every created light as persistent and instances it itself,
    // so this is pure per-light CPU and lock cost there. 1 = the old calls
    // (runtimes without persistent lights). ([Lights] DrawEachFrame,
    // default 0.)
    bool  lightsDrawEachFrame;
    // Lights within this many game units of the camera get
    // ignoreViewModel + ignoreFirstPersonPlayerShadow so the 1st-person
    // arms/weapon can't shadow the whole scene from a light at arm's reach
    // (the classic flashlight-through-viewmodel artifact; BetaRT sets these
    // on its held-torch light). Re-evaluated on every snapshot diff (~1Hz +
    // cell changes) via the live-update path. 0 = disabled.
    float lightsNearCameraIgnoreVMUnits;  // default 150
    // Light audit (2026-09-24; evidence in the ExtractCellLights block comment).
    // [Lights] IntensityMode: 0 = legacy radiance fade * 0.1 * radius (flux grows
    // with radius cubed); 1 = engine-matched (default): the sphere's irradiance
    // at MatchFraction x radius equals the engine's fade x colour x window
    // there, so brightness no longer depends on the radius.
    uint32_t lightsIntensityMode;   // default 1
    float    lightsMatchFraction;   // default 0.5 (fraction of the FO4 radius)
    // [Lights] UseRefOverrides: apply the reference's XRDS radius delta and
    // XLIG fade/FOV deltas as the engine does. Default true.
    bool     lightsUseRefOverrides;
    // [Lights] SpotShaping: LIGH flags 0x400/0x4000 become cone-shaped Remix
    // lights aimed along the engine's NiSpotLight direction. Default true.
    bool     lightsSpotShaping;
    // [Lights] HonourEngineState: skip lights the engine does not show --
    // disabled references, fade <= 0, app-culled light nodes, and Off By
    // Default lights (unpowered workshop lights) whose live dimmer is 0.
    bool     lightsHonourEngineState;
    // Light audit 2 (2026-09-24, lights at the foot of lamp posts):
    // [Lights] UseLiveWorldPosition: place a LIGH reference's light at its
    // live NiLight's world translate (the model's P-AttachLight point, the
    // attach reference's node) instead of the REFR origin. Default true.
    bool     lightsUseLiveWorldPosition;
    // [Lights] EngineLightList: also submit lights the engine renders with no
    // LIGH reference (workshop objects' addon-node lights, NIF lights), from
    // the ShadowSceneNode light lists. Default true.
    bool     lightsEngineLightList;
    // [Lights] TransientLights: every frame, send lights new to the engine's
    // light list (muzzle flashes, projectiles, explosions, flamer flames) and
    // drop the ones it removed, instead of waiting for the ~1 s poll.
    // Default true.
    bool     lightsTransientLights;
    // [Lights] FollowIntervalFrames: re-read live light positions every N
    // frames between the ~1 s full polls, so lights on moving objects
    // (workshop placement, doors) follow them. 0 = only at full polls.
    // Default 1. FollowMinMoveUnits: update threshold (default 1).
    uint32_t lightsFollowIntervalFrames;
    float    lightsFollowMinMoveUnits;
    // [Lights] NearFieldBoostMax (engine-matched mode): the emitter sphere
    // grows to MatchFraction x radius / sqrt(this), so a surface touching the
    // light is at most this many times as bright as the match point (the
    // engine: 1.78x). 0 = off (emitter 0.025 x radius, up to 400x). Default
    // 64. MaxEmitterRadius caps that growth in game units (default 24) so a
    // light beside a wall does not reach through it.
    float    lightsNearFieldBoostMax;
    float    lightsMaxEmitterRadius;
    // [Lights] EditorFaceMatch: while the character editor is open, a light
    // closer to the player's face than its match point is dimmed to the game's
    // brightness at the face. Default 1; 0 = off.
    bool     lightsEditorFaceMatch;
    // Lights-4 (2026-09-26). [Lights] EngineListSanity: drop engine-list
    // lights the engine does not render here -- BSLight switched off
    // (+0x17C, the lights loop skips it; run35/36: 40+ big lights spread over
    // the whole map; parentless lights are kept: the Pip-Boy light is one), fade > 25 (vanilla
    // tops out at 15; a caustic gobo light had 160), or farther than
    // EngineListMaxDistance game units from the player (default 16384, past
    // the uGrids=5 loaded area; catches lights whose world transform is still
    // origin-relative). Rejections are counted and audited. Default true (bug
    // fix). FollowFadeRatio: the follow pass takes an engine-list light's
    // live fade when it changed by more than this factor (explosions decay
    // instead of holding their peak), 0 = off; default 1.5.
    bool     lightsEngineListSanity;
    float    lightsEngineListMaxDistance;
    float    lightsFollowFadeRatio;
    // [Lights] Flicker: placed lights that flicker or pulse in the game do so,
    // with the brightness the game gives them (light_rules.h). 1 = live, 0 =
    // steady at the average. Default 1. Live needs LiveUpdate,
    // UseLiveWorldPosition and FollowIntervalFrames > 0; the average is used
    // without them.
    bool     lightsFlicker;
    // [Lights] VolumetricScale: remixapi volumetricRadianceScale for every
    // light (the froxel volumetrics and the aerial perspective's local-light
    // in-scatter). 1 = unchanged; default 1.
    float    lightsVolumetricScale;
    // [Lights] PlayerLightHaze: VolumetricScale's extra factor for the all-round
    // light the player carries. Around the camera it lights all the fog in view.
    // 0 = it lights surfaces only; default 0.
    float    lightsPlayerLightHaze;
    // [Lights] FixtureLights: the vanilla fixtures in fixture_lights_data.inc
    // light from what glows in them, not from the game's point. Default true.
    bool     lightsFixtureLights;
    // [Lights] FillLights (docs/LIGHTS.md, "Fill lights"): placed lights that
    // only fill or bounce. 0 = every light sent, 1 = fills that a real light
    // covers are left out, 2 = every fill is left out. Default 1.
    // FillLightMaxFade: fills brighter than this fade stay; default 2.
    // FillLightCoverUnits: a real light this close covers a fill, or within
    // the larger radius of the two, up to 1024; default 256.
    uint32_t lightsFillLights;
    float    lightsFillLightMaxFade;
    float    lightsFillLightCoverUnits;
    // [Lights] WindowLights (docs/LIGHTS.md, "Window lights"): interiors take
    // their daylight through the windows of window_lights_data.inc. 0 = the
    // game's daylight stand-ins, 1 = open panes and window lights replace the
    // stand-ins they cover. Default 1.
    // WindowOpenPanes: an open window loses its black backing and glow card,
    // so the sky lights the room; off = every window gets a light. Default
    // true. Read when a window's shapes resolve.
    // WindowGlass: an open window's glow card becomes clear glass; off = it
    // is left out. Default true. Read when a window's shapes resolve.
    // WindowLightIntensity: brightness of the window lights; default 1.
    // WindowPaneGlow: glow of a shut window's glow card or lit sheet, times
    // its own and the region's brightness for the hour, none at night;
    // default 0.25. Read when the shape resolves.
    // WindowGlassDirt: an open window's glass is old glass: the pane's own
    // scratched glass texture sets its transmittance, with a slight tint;
    // off = clear glass. Default true. Read when the shape resolves.
    // WindowGlassHaze: the dust on that glass glows with daylight, at this
    // emission times the region's brightness for the hour, none at night;
    // 0 = no haze. Default 0.001. Read when the shape resolves.
    uint32_t lightsWindowLights;
    bool     lightsWindowOpenPanes;
    bool     lightsWindowGlass;
    float    lightsWindowLightIntensity;
    float    lightsWindowPaneGlow;
    bool     lightsWindowGlassDirt;
    float    lightsWindowGlassHaze;
    // [Lights] Gobos: a spot light whose LIGH names a gobo texture (NAM0)
    // projects it through the Remix API (remixapi_LightInfoGoboEXT, API 1.8).
    // The texture is read from the game's files once and uploaded under a
    // hash of its path. Default true. Read when a light is sent.
    // GoboRotation: turns every gobo image around the spot axis, in degrees.
    // Default 0. Read when a light is sent.
    // GoboEmitterRadius: the largest emitter, in game units, of a spot light
    // that projects a gobo. A wide emitter blurs the image; the radiance is
    // scaled so the light is as bright as before. 0 = the usual emitter.
    // Default 1. Read when a light is sent.
    bool     lightsGobos;
    float    lightsGoboRotation;
    float    lightsGoboEmitterRadius;
    // [Lights] EmittanceRegions: placed lights and window lights with an
    // emittance region take the region's color for the hour, so daylight
    // stand-ins dim at night. Default true.
    bool     lightsEmittanceRegions;
    // [Logging] LightAuditMax: one [LightAudit] line per light reference the
    // first time it is seen, plus one per created Remix light, up to this
    // many references. 0 = off. Default 0.
    uint32_t lightAuditMax;

    // [Skinning]
    bool  skinningEnabled;   // Extract and animate skinned meshes (characters, creatures)
    bool     liveFaces;     // faces talk, blink and show moods; off = they stay as first sent
    uint32_t faceEveryTicks;  // one face is compared once in this many ticks (0 and 1 = on every tick)
    uint32_t facesPerTick;    // no more faces than this are sent in one tick, the others wait for the next
    // Bone-update throttle for actors that matter less (2026-09-22). Every
    // bone set the plugin sends makes the runtime re-skin the mesh and refit
    // its BLAS, so fewer sets for actors nobody is looking at save CPU on
    // both sides. Actors inside skinnedThrottleKeepRadius (game units, from
    // the camera) always update every tick. Beyond it, an actor outside the
    // view cone updates every skinnedOffscreenUpdateInterval ticks, and one
    // farther than skinnedFarUpdateDistance every skinnedFarUpdateInterval
    // ticks (the larger interval wins). Intervals of 1 and a distance of 0
    // turn the respective throttle off. Defaults on since fo4/contract
    // (off-screen every 2nd tick, beyond 6000 units every 2nd tick): the
    // runtime spec asks for animation LOD on distant actors.
    // Off-screen actors still show in reflections and shadows, which then
    // animate at the reduced rate.
    uint32_t skinnedOffscreenUpdateInterval;  // [Skinning] OffscreenUpdateInterval, default 2
    float    skinnedFarUpdateDistance;        // [Skinning] FarUpdateDistance, default 6000 (0 = off)
    uint32_t skinnedFarUpdateInterval;        // [Skinning] FarUpdateInterval, default 2
    // An actor the engine stopped drawing is dropped from the ray-traced
    // scene only when it is near the camera (512 units) or inside the view
    // cone; off screen, the engine's own view culling is the likely reason,
    // so it keeps drawing with its last bones (and keeps receiving bone
    // updates at the off-screen throttle rate). Stops actors behind the
    // camera vanishing from shadows/reflections and being rebuilt on the
    // turn back. ([Skinning] StaleHideOnScreenOnly, default 1; 0 = old.)
    bool     skinnedStaleOnScreenOnly;
    // Residency from the engine's load state instead of its draws (redesign
    // phase 7). Tick finds each skinned part's owning reference (TopFadeNode
    // root +0x110) and reads: 3D loaded, root not app-culled, not disabled/
    // deleted, parent cell attached (state 8). Loaded actors stay in the
    // scene while the engine culls or occludes them, holding each part's
    // last drawn/undrawn verdict (hats over hair) until the actor is drawn
    // again; unloaded/disabled/detached ones drop even off screen. The
    // player and parts whose owner cannot be read keep the stale logic
    // above. ([Skinning] ResidencyFromEngine, default 1; 0 = off.)
    bool     skinnedResidencyFromEngine;
    // Bone updates for actors kept only by that residency (the engine is not
    // drawing them): every N ticks. 1 = the normal throttle only.
    // ([Skinning] ResidencyHeldUpdateInterval, default 4.)
    uint32_t skinnedResidencyHeldUpdateInterval;
    float    skinnedThrottleKeepRadius;       // [Skinning] ThrottleKeepRadius, default 1024
    // Animation sync for rigid attachments (2026-09-23, "fix E"). Rigid
    // (non-skinned) geometry hanging off an actor's skeleton or the 1st-person
    // root -- hair pieces, weapons and mods, helmets, Pip-Boy parts -- has its
    // world transform re-read in Tick, right after the skinned bone read, and
    // that pose owns the instance: the GetRenderPasses fire (an earlier moment
    // of the engine's overlapped frame) no longer writes it, and OnFrame
    // applies it without the pose deadband. Off = the fire-time pose, as
    // before. ([Skinning] SyncRigidAttachments, default 1.)
    bool     skinnedSyncRigidAttachments;
    // When the animated pose is sampled (2026-09-23 stop-motion report).
    //   1 = render time: bones are snapshotted in the GetRenderPasses detour
    //       when the engine builds each skinned shape's passes, rigid
    //       attachments keep their fire-time pose, and the camera + 1P camera
    //       bone are latched at the first render pass of the frame -- all the
    //       state the game itself drew that frame.
    //   0 = Present time (old): bones, SyncRigidAttachments and the camera
    //       latch read in Tick, while the engine's next-frame update is
    //       already rewriting them ([AnimSync] bone movedDuringTick, run 17).
    // ([Skinning] BoneSource, default 1.)
    uint32_t skinnedBoneSource;
    // Dismemberment segments (2026-09-23 gore-cap fix). Actor meshes are
    // BSSubIndexTriShape: the engine draws only the index ranges of shown
    // segments, and the gore caps / neck stumps are segments it keeps hidden
    // until that body part is severed. The resolver submits only the shown
    // ranges, and Tick re-resolves the part when the shown set changes (a
    // limb is severed). Off = the whole index buffer, caps included.
    // ([Skinning] DismemberSegments, default 1.)
    bool     skinnedDismemberSegments;
    // A body whose vertices a mod exchanged after it was first drawn is made
    // again (SkinGeometrySignature). ([Skinning] FollowBodyChanges, default 1.)
    bool     skinnedFollowBodyChanges;
    // Skip skinned parts whose own app-culled bit (NiAVObject flags bit 0) is
    // set: the engine's direct hide for a part (cap shapes, suppressed
    // pieces). Re-read every few ticks. ([Skinning] HideAppCulledParts,
    // default 1.)
    bool     skinnedHideAppCulledParts;
    // FaceGen segments (2026-09-23 neck-gore follow-up). FaceGen head parts
    // become BSDynamicTriShape at load and keep their NIF segment data at
    // +0x188 (not +0x170). The neck gore (MaleNeckGore / FemaleNeckGore,
    // head part type 7 "Meatcaps") is hidden on an intact NPC by hiding all
    // its segments (Actor_UpdateHeadPartVisibility 0x140506130) and shown on
    // decapitation (Actor_DismemberLimb 0x140C89230 shows sub-segment 101).
    // The DismemberSegments path now reads those segments too. Needs
    // DismemberSegments. ([Skinning] FaceGenSegments, default 1.)
    bool     faceGenSegments;
    // Precision anchor for skinned bones (2026-09-27 wavy-vertices report).
    // Bone matrices used to carry absolute Beth world translations (50k-
    // 200k units), so the runtime's fp32 GPU skinning rounded every vertex
    // at that magnitude (~0.01-0.05 units of per-vertex noise that changes
    // as the pose changes: "wavy" actors far from the world origin). On,
    // each skinned part keeps a coarse, rarely-moving anchor near its root
    // bone; bone translations are sent relative to it and the anchor goes
    // into the instance transform, where it is applied once per instance
    // like static geometry. Always on.
    // [Skinning] BoneGuard (default 1): a skinned part whose live bones are
    // spread far wider than its bind pose allows (one bone at a rest/local
    // value near the world origin, say) keeps its last good bone set, or
    // is hidden when it has none, until its bones look sane again. The
    // allowed spread is BoneGuardFactor x the part's bind extent + 256
    // units. Log: [SkinGuard].
    bool     skinnedBoneGuard;
    float    skinnedBoneGuardFactor;
    // [Skinning] RebindWait: bones bound to new world transforms (a part
    // registers, or the engine points it at other nodes) are not sent until
    // the engine has written them in the shape's scene graph; the part keeps
    // its last set meanwhile. Log: [SkinRebind].
    bool     skinnedRebindWait;
    // [Skinning] BoneAxisScales: apply the per-bone body-weight scales the
    // engine keeps on each skin instance (thin / muscular / large NPCs;
    // bodies, clothes and armour). Off = every actor at the race's base
    // shape (slimmer than the game draws most NPCs). Log: [BoneScale].
    bool     skinnedBoneAxisScales;

    bool  viewModelEnabled;  // Render the 1st-person arms/weapon/Pip-Boy (synthetic-space remap)
    bool  viewModelBoneConventionFix;  // Camera bone is NIF-camera-convention {right,up,back} vs cameraNode {right,fwd,up}
    // Submit a second SetupCamera of type VIEW_MODEL each frame (2026-07-18,
    // BetaRT recipe): same pose as the world camera, but with the game's
    // 1st-person FOV (the engine's rule, horizontal on a 16:9 basis)
    // and a small near plane. The runtime renders VIEW_MODEL-categorized
    // geometry with this camera, so the arms/weapon keep their own FOV when
    // the world FOV changes (ADS zoom, FOV mods) instead of distorting.
    bool  viewModelSeparateCamera;     // default true
    // Move the view-model anchor by the weapon's zoom-data camera offset,
    // scaled by the aim-down-sights blend, as FirstPersonState::
    // GetTranslation moves the game camera. Taller sights (reflex, scopes)
    // carry an offset; hip fire and sights without one are unchanged.
    bool  viewModelSightOffset;        // default true
    // Anchor the view model on the first-person NiCamera's world position,
    // which FirstPersonState::GetTranslation places the game camera at,
    // instead of the Camera bone it hangs under.
    bool  viewModelAnchorNiCamera;     // default true
    // Scale a first-person sight reticle about the camera onto the sight's
    // glass (or a fixed depth when none is drawn). Its screen position stays
    // the same; it no longer floats far in front of the weapon.
    bool  viewModelReticleOnSight;     // default true
    // Manual vertical-FOV override for the view-model camera, degrees.
    // 0 = auto (the game's 1st-person FOV, see CameraState::fov1stY).
    float viewModelFovOverride;        // default 0
    // Tag viewmodel draws with REMIXAPI_INSTANCE_CATEGORY_BIT_VIEW_MODEL so
    // the runtime applies its view-model handling (separate camera above,
    // rtx.viewModel.* options). Buckets are split by the flag so a mesh
    // shared between a 1P part and a world object can't be mistagged.
    bool  viewModelCategoryTag;        // default true
    // Live render-target texture refresh period, in game frames. A mesh
    // texture that is a render target the engine draws into at runtime
    // shows, with a one-shot capture, whatever was in it at resolve time
    // (blank). The Pip-Boy screen feed below does not use it. Drawables whose
    // extraction detected an RT-backed texture get a SHADOW re-resolve every
    // this-many frames while the engine is drawing them: a new texture
    // generation extracts asynchronously while the old instance keeps
    // rendering, then SubmitDrawable swaps the handles in place (no flicker).
    // 0 = off (static capture, old behavior).
    uint32_t viewModelScreenRefreshFrames;  // default 12

    // Pip-Boy screen FEED (2026-07-18 v2). The screen material's texture is
    // NOT the Scaleform RT (log-proven: [LiveTex] silent while Screen:0
    // submits fine) -- the engine composites the UI onto the screen mesh
    // via a separate draw the capture pipeline never sees. Instead, the
    // overlay's multi-layer capture routes the Pip-Boy Scaleform layer onto
    // the submitted "Screen:0" viewmodel drawable as its diffuse+emissive
    // (the mesh's own UVs are the engine's mapping for exactly this
    // content). PipboyScreenFeed tints it on the GPU every frame and
    // re-points the screen texture in place (remixapi_ReplaceD3D11TextureEx).
    // The fed layer is dropped from the full-screen composite while the feed
    // is live (the giant floating Pip-Boy UI). The tint applies live; the
    // emissive scale is part of the material and applies on re-resolve.
    bool  pipboyScreenFeed;           // default true
    float pipboyScreenTintR;          // default 0.08 (vanilla fPipboyEffectColor)
    float pipboyScreenTintG;          // default 1.00
    float pipboyScreenTintB;          // default 0.09
    float pipboyScreenEmissiveScale;  // default 1.5

    // [ViewModel] GlowFollowsExposure / GlowReferenceExposure (2026-12-15,
    // "Pip-Boy screen blown out"). The Pip-Boy screen, its lights and other
    // glowing view model parts emit at a fixed level. The Halo Meter lifts
    // dark scenes by several stops and ignores the view model, so the lift
    // reached the screen too and turned it into flat clipped green (readable
    // with auto exposure off, at exposure 1.15). On: the plugin turns on the
    // runtime's rtx.hostCalibration.exposureRelativeViewModelEmissive and
    // sets viewModelEmissiveReferenceExposure, so view model glow keeps the
    // on-screen level it has at that exposure. Live.
    bool  viewModelGlowFollowsExposure;   // default true
    float viewModelGlowReferenceExposure; // default 1.15 (2^0.2, the release exposureBias)

    // [Overlay] PipboyPresentation (2026-09-26, "duplicated Pip-Boy screen"
    // outside Power Armor). With the screen feed live the Pip-Boy UI showed
    // twice: fed onto the wrist Screen:0 mesh AND composited as the panel
    // above. One presentation at a time:
    //   0 = both (the old behaviour: feed + the centered panel)
    //   1 = panel only: no feed and no projection; the wrist mesh keeps its
    //       own screen texture and the Pip-Boy layer composites as a panel
    //   2 = follow the game (2026-09-26 run 36 follow-up, now the default):
    //       wrist only while the game shows the Pip-Boy on the wrist (Screen:0
    //       live and firing). In Power Armor the game shows the Pip-Boy on
    //       the dashboard screen; MenuScreenProjector draws it there (game
    //       1.11.191), or the layer composites as a panel on a frame it drew
    //       nothing (other versions, Pip-Boy removed). There is no vanilla INI/menu switch for the
    //       mode (none in Fallout4.exe's setting strings); the engine picks it
    //       from whether the wrist Pip-Boy is present, and so does this.
    uint32_t pipboyPresentation;      // default 2

    // [Overlay] PipboyUseFinalTarget (2026-09-26, Pip-Boy cursor A/B). Run 36
    // census: while the Pip-Boy is open a SECOND 876x700 R8G8B8A8 target gets
    // one forwarded draw right after the Pip-Boy layer (never cleared, never
    // recorded as a layer: 0x...90B0 next to layer 0x...91E0). The Pip-Boy's
    // Interface3D renderer owns the cursor (CursorMenu kAssignCursorToRenderer)
    // and the captured layer has no cursor, so that second target may be the
    // renderer's final image. On: panel and wrist feed use it in place of the
    // layer whenever it was drawn this frame.
    bool pipboyUseFinalTarget;        // default true

    // [Overlay] Interface3DCapture. Interface3D renderers draw their
    // main-screen pass (RVA 0x0A3D100) straight into the swapchain backbuffer
    // or the scene target, which Remix replaces: the Power Armor helmet HUD
    // (PowerArmorRenderer) and menu 3D such as the lockpicking lock. On: such
    // passes are redirected into a plugin target and composited as a UI layer
    // (see interface3d_capture.h). Not composited: the last screen-model pass
    // of a frame (the interface target the overlay already shows) and screen
    // models drawn into the scene target (menu backgrounds such as the
    // loading-screen model). Scene-target passes need game 1.11.191.
    // Needs HudOverlayEnabled + MultiLayerCapture. Interface3DCaptureRain
    // does the same for HUDRainRenderer (rain on the PA visor), default 0:
    // untested, and it may sample the stale game frame.
    bool interface3dCapture;          // default true
    bool interface3dCaptureRain;      // default false

    // [Overlay] KeepInterface3DOutOfWorld (2026-12-10). Shapes an Interface3D
    // renderer draws with its own camera (HUD glass/shadow quads, menu
    // backgrounds, the loading-screen model, the lockpicking lock) are not
    // captured as world geometry: by the renderer's main-screen pass and by
    // their scene-graph root (see interface3d_capture.h). Off: the old
    // behaviour, where they floated near the world origin in the path-traced
    // scene. Live.
    bool keepInterface3DOutOfWorld;   // default true

    // [Overlay] WorkshopHighlight (2026-12-13). Workshop mode: show the game's
    // own outline / glow on the selected object instead of its helper target,
    // which the overlay took for a menu (see workshop_highlight.h). Needs
    // HudOverlayEnabled + MultiLayerCapture. Live.
    bool workshopHighlight;           // default true

    // [Overlay] MenuScreenProjector. A menu on the pooled 876x700 target
    // (terminals, the Power Armor Pip-Boy) reaches the screen through the
    // shapes its Interface3D renderer tags as the menu's screen, viewed with
    // the camera the game hit-tests the cursor with. On: the plugin draws
    // those shapes, textured with the menu target, into a window-sized UI
    // layer, and the 876x700 layer leaves the panel composite on every frame
    // the projection covered the screen; otherwise it shows as a panel. Not
    // while the wrist screen feed shows the Pip-Boy, nor for the Pip-Boy with
    // PipboyPresentation 1. Game 1.10.163, 1.10.984, 1.11.191 and 1.11.240
    // only (see menu_screen_projector.h).
    // Live.
    bool menuScreenProjector;         // default true

    // [Overlay] ScreenSpaceMenuCapture. Menus no Interface3D renderer owns
    // draw in the UI's screen-space menu pass (RVA 0x1A81BB0) into whatever
    // slot 0 holds; with the Pip-Boy up that is the swapchain backbuffer,
    // which Remix replaces. With mouse and keyboard the cursor is such a menu
    // (only a gamepad assigns it to the Pip-Boy renderer), so it was missing.
    // On: while that pass runs with the backbuffer in slot 0, its binds are
    // redirected into a plugin target that composites as the topmost UI layer
    // (see screen_menu_capture.h). Passes that draw to any other target, and
    // the main menu (backbuffer = UI RT), are left alone. Needs
    // HudOverlayEnabled + MultiLayerCapture. Default 1. Live.
    bool screenSpaceMenuCapture;      // default true

    // [Overlay] Multi-layer UI capture (2026-07-18). FO4's Scaleform UI is
    // NOT one surface: the HUD/interface RT, the main menu, the Pip-Boy,
    // and terminals each composite into their OWN render target, so the
    // single locked-RT capture only ever shipped the HUD layer. Every
    // Scaleform target shares one fingerprint -- an R8G8B8A8 DEFAULT-usage
    // texture cleared to transparent black at the start of its UI pass,
    // then sole-bound and drawn. When enabled, ALL such layers are captured
    // each frame and CPU-composited in clear order into the one overlay
    // image DrawScreenOverlay ships; draws to any recognized layer also
    // open the raster-suppression UI phase (fixes menus whose draws never
    // touched the locked RT). 0 = legacy single-RT capture.
    bool overlayMultiLayer;  // default true

    // [Overlay] UI glow A/B knobs (2026-09-23). The runtime composites the
    // overlay after tonemapping/DLSS/post in display-encoded space with
    // correct premultiplied math, so a halo around the HUD is in the
    // captured pixels, not added by the runtime. These let the user compare
    // how the RT is interpreted, live.
    //   UiAlphaMode 0 = premultiplied (Scaleform output; mathematically
    //     correct), 1 = straight (colour weighted by alpha AGAIN, like a
    //     SrcAlpha/InvSrcAlpha composite: faint glow falls off as a^2).
    //   UiAlphaCutoff: alpha at or below this (0..1) is dropped entirely.
    //   UiGamma 0 = as captured, 1 = decode sRGB->linear, 2 = encode
    //     linear->sRGB (colour only).
    //   UiSkipLayerMask: bit i drops recorded UI layer #i ([UILayer] log).
    // Gamma needs the CPU path: while it is set, the GPU HUD overlay is
    // bypassed. Cutoff runs on the GPU path when the runtime exports
    // remixapi_DrawScreenOverlayD3D11Ex, and falls back to the CPU path
    // otherwise.
    uint32_t overlayUiAlphaMode;     // default 0
    float    overlayUiAlphaCutoff;   // default 0.005
    uint32_t overlayUiGamma;         // default 0
    uint32_t overlayUiSkipLayerMask; // default 0

    // [Overlay] UiHiddenClearFrames (2026-09-23, console `tm`). After this
    // many consecutive presents with no UI layer drawn or bound, the overlay
    // is cleared (GPU layer set emptied, CPU image dropped) instead of
    // holding the last captured HUD forever. 0 = never clear (old behaviour).
    uint32_t overlayUiHiddenClearFrames; // default 4

    // Capture the FO4 main menu (2026-07-22). The main menu's Scaleform
    // target is a full-screen R8G8B8A8_UNORM DEFAULT RT identical to the HUD
    // fingerprint EXCEPT it clears to OPAQUE black {0,0,0,1} instead of
    // transparent {0,0,0,0} (field-verified), so the transparent-only gate
    // rejected it: the menu was never detected, its draws never forwarded
    // (fwdUI=0), and it rendered black. When on, opaque-black full-screen
    // clears are accepted for UI-RT detection -- but ONLY while no UI RT is
    // locked yet (the menu / each load's pre-detection window), so a gameplay
    // scene/post buffer cleared to opaque black is never grabbed (by gameplay
    // the transparent HUD/loading RT is already locked). 0 = legacy
    // transparent-only detection (main menu stays black).
    bool captureMainMenu;    // default true

    // [Emissive]
    bool  emissiveGlowMapsEnabled;  // Extract glow map textures from BSLightingShaderMaterialGlowmap
    // [Emissive] GlowMapEngineEmit (default true): a glow map emits only when
    // the property's emit colour is non-black (BGSM EmitEnabled), at the
    // engine's strength pow(colour * scale, 2.2) (linear value kept above 1).
    bool  glowMapEngineEmit;
    // [Emissive] GlowMapColor (default true): a glow map takes the hue of its
    // material's emit colour, as in the engine (red cage bulbs, warm subway
    // lamps). Needs GlowMapEngineEmit. Read when a shape resolves.
    bool  glowMapColor;
    // [Emissive] SkipFaintGlow (default true): a glow map the game draws too
    // faintly to see does not emit (LightRules::GlowTooFaint). Needs
    // GlowMapEngineEmit. Read when a shape resolves.
    bool  skipFaintGlow;
    // [Materials] HonorTextureClamp (default true): sample with the material's
    // eTextureClampMode (BGSM tile flags) instead of always repeating.
    bool  honorTextureClamp;
    // [Materials] SolidShapes (default true): shapes listed in
    // Data\FO4Remix\SolidShapes are sent without their alpha test
    // (shape_keys.h).
    bool  solidShapes;
    // [Materials] OpaqueWithoutHoles (default true): the same for every shape
    // that shows no hole of its picture (picture_holes.h).
    bool  opaqueWithoutHoles;
    bool  emissiveColorEnabled;     // Use emissive color/scale from BSLightingShaderProperty
    float emissiveIntensity;        // Global multiplier on FO4's fEmitColorScale
    // [Emissive] LiveEmission (default true): shapes whose emissive the game
    // animates (a controller on the lighting property: lamps switched by power
    // or by hand, signs, flickering lights) get their material rebuilt in place
    // when the emissive changed. Off = the emissive of the first resolve stays.
    bool  emissiveLive;
    // [Emissive] EffectEmitters (2026-09-24 light audit): submit effect-shader
    // (BSEffectShaderProperty) geometry that is a light source -- the Institute
    // light strips and fixture tubes, fluorescent tubes, console glows -- as
    // emissive meshes. The plugin used to hook only lighting and water shader
    // properties, so all effect geometry was missing from the path tracer.
    // Beams, mist, glass (falloff / soft / refraction flags), palette effects
    // and glow sprites stay out (visual effects: [Effects] below).
    bool  effectEmitters;              // default true
    float effectEmitterMinStrength;    // max(base colour) x base colour scale; default 1.2
    float effectEmitterIntensity;      // multiplier on the base colour scale; default 1.0
    // Skip base textures that are sprites or see-through (glow, smoke, spark,
    // puff, bits, fire, flare, reticle, window, scratchedglass) and shapes
    // named *window* / *beam*. Default true.
    bool  effectEmitterSkipSprites;
    bool  logEmissive;              // Log emissive extraction details

    // [Effects] (2026-09-26): the rest of the effect-shader geometry --
    // weapon and impact effects, fire, explosions, smoke, sparks. The game
    // draws it with BSEffectShaderProperty (meshes: muzzle flashes, beams,
    // flame cards, shells) and NiParticleSystem (CPU-simulated billboards).
    // None of it reached the path tracer (only [Emissive] EffectEmitters
    // light sources did), and the game's own raster of it is suppressed and
    // hidden under the Remix output. Effect drawables are drawn per frame,
    // only while the engine draws them; particle systems are rebuilt as
    // camera-facing quads each frame into one refreshed mesh per system.
    bool     effectsEnabled;            // [Effects] Enabled, default false (A/B)
    bool     effectsMeshes;             // [Effects] Meshes, default true
    bool     effectsParticles;          // [Effects] Particles, default true
    uint32_t effectsMaxParticles;       // [Effects] MaxParticles per system, default 2048
    // [Effects] CheapParticleUpdates, default true, live: each system sends its
    // live particles rounded up to a power-of-two step (particle_upload_math.h)
    // instead of its full size, and the plugin turns on the runtime's in-place
    // refresh (rtx.hostImport.refreshGeometryInPlace) and particle BLAS rebuild
    // (rtx.rebuildParticleBlas). Same image; off is the A/B baseline.
    bool     effectsCheapParticleUpdates;
    // Leave out effect-shader geometry that only fakes light: beam, shaft
    // and cone cards, mist cards, glow and halo sprites, lens flares
    // (Effects::FakeLightMeshReason). Path tracing and volumetrics make the
    // real light. Applies to effect emitters and visual effects.
    bool     effectsSkipFakeLightMeshes;
    // Multiplier on the base colour scale used as an effect's material
    // emission (Effects::ComputeFxEmission).
    float    effectsEmissiveIntensity;  // default 1.0
    float    effectsParticleSize;       // multiplier on particle quad size, default 1.0
    // [Effects] MaxParticleHalfSize: cap on a particle quad's half extent
    // (FO4 units, after aspect). Vanilla systems stay under ~100; a quad past
    // the cap is clamped and logged (Effects::CaptureParticles). 0 = no cap.
    float    effectsMaxParticleHalfSize;  // default 2048
    // [Effects] RainSceneParticles: draw the Textures\Effects\RainScene
    // splash/drip systems FO4 spawns around the player in rain. Default true.
    bool     effectsRainSceneParticles;
    // [Effects] PaletteRowBands: palette particles (fire, smoke) take their
    // own palette row per particle. The runtime makes the albedo as this many
    // bands, one palette row each, and each particle's UVs pick the band of
    // its row (needs the made albedo's revision 2, API 1.9). 0 or 1 = one
    // row for the whole system. Default 16.
    uint32_t effectsPaletteRowBands;
    // [Effects] PaletteRowGamma: a particle's palette row is pow(grey, this)
    // x the base colour's green. 1 = linear in the grey.
    float    effectsPaletteRowGamma;
    // [Effects] PaletteAlpha: fire and smoke particles whose material takes
    // its opacity from the palette (SLSF1 GreyscaleToPalette_Alpha) fade and
    // thin out as in the game: the palette's alpha, fitted as a ramp on the
    // texture alpha times a curve of the particle alpha
    // (BsExtraction::FitPaletteAlpha). Default true.
    bool     effectsPaletteAlpha;
    // [Effects] PaletteVertexRows: effect meshes with a palette colour take
    // the palette row of each vertex (its colour's grey x the base green) as
    // a vertex colour relative to the baked row, so a laser muzzle ring
    // fades to black at its rim as in the game. Default true.
    bool     effectsPaletteVertexRows;
    // [Effects] GlowSheets: see-through effect meshes the game draws unlit (distant clouds, mist,
    // flames) give their picture's light in proportion to their opacity, like particles. Without it
    // the runtime leaves their glow out where they are see-through and shows it in full where they
    // are solid: dark smudges with glaring cores. Solid ones (burning logs, coals) only glow, and
    // no light falls on them. Default true.
    bool     effectsGlowSheets;
    // [Effects] LitSheets: see-through effect meshes the game lights (foam, mist, steam) take their
    // light layer by layer from the air's light, like smoke, instead of from a neighbouring pixel,
    // which leaves a pattern of dots. The strength of that light is the runtime's
    // rtx.volumetrics.volumetricConsumerGain. Default false.
    bool     effectsLitSheets;
    // [Effects] SkyLitParticles: outdoor smoke and dust particles (lit, not
    // additive) take the sky's light as well as the lamps' and the sun's
    // (remixapi_MaterialInfoOpaqueSkyLitParticleEXT). Default true.
    bool     effectsSkyLitParticles;
    // [Effects] RasterSmoke, default true, live: smoke, dust, steam and mist
    // (alpha-blended particles that do not glow, src/particle_route.h) are
    // drawn by the runtime's raster particle pass instead of path traced.
    // They then no longer show in reflections, glass or water. Needs a
    // runtime with remixapi_DrawParticleBatch; without it they stay traced.
    bool     effectsRasterSmoke;
    // [Effects] SmokeInReflections, default true, live: with RasterSmoke,
    // each raster smoke system is also sent as a ray-traced copy that only
    // reflection, refraction and indirect rays see
    // (remixapi_InstanceInfoRayVisibilityEXT, SECONDARY_ONLY), so the smoke
    // shows in mirrors, glass and water again; its raster batch hides behind
    // those surfaces (HIDE_BEHIND_PSR). Not for the player's own effects.
    // Needs a runtime that reports the struct; without it nothing changes.
    bool     effectsSmokeInReflections;
    // [Effects] SoftDepth, live: smoke, mist and glows with the game's Soft_Effect flag fade out before the
    // surface behind them over their own Soft Falloff Depth (remixapi_InstanceInfoSoftEdgeEXT and the soft
    // distance of smoke batches). Off = one distance for all. Default true.
    bool     effectsSoftDepth;
    bool     effectsLensFlares;          // [Effects] LensFlares: the game's lens flares (fo4_lensflare effect)
    // [Effects] LensFlareStrength (2026-12-15, "lens flares on weapon shots are intense"): multiplier on every
    // flare sprite's colour the plugin sends. The effect's own strength (4, fitted to explosions in daylight) stays;
    // at night a shot's flares (a Tesla rifle's long streaks) covered the screen. Default 0.35. Live.
    float    effectsLensFlareStrength;
    bool     effectsLog;                // [Effects] Log: capped classification/submit lines
    // Lighting-shader shapes with the Refraction flag (SLSF1 bit 15): the
    // distortion shells of explosions and impacts (ExplosionGrenadePlasma:
    // empty diffuse, DarkSwirlsInvertTile_n normal, refraction strength 0.8).
    // The engine only uses them to warp the scene behind; submitted they drew
    // as solid spheres. Skipped whatever [Effects] Enabled says. Default true.
    bool     effectsSkipRefraction;
    // Lighting-shader shapes whose NiAlphaProperty has a controller
    // (BSNiAlphaPropertyTestRefController: plasma / cryo goo and ash piles
    // dissolving, fading impact meshes). With [Effects] Enabled they become
    // visual effects: per frame, private mesh, the live alpha-test threshold
    // and property alpha applied each frame. Without it they are left out.
    bool     effectsAnimatedAlpha;      // default true
    // World effect meshes with view-angle falloff (explosion fireball
    // domes, shockwave shells): the falloff fades each vertex every frame,
    // as the effect shader does per pixel. Without it they draw as solid
    // shells with hard edges. Default true.
    bool     effectsFalloffShells;
    // World effect meshes with controllers on their shader property take the
    // engine's live base colour, emissive multiple, alpha, falloff and UV
    // offset and scale every frame (per vertex, refreshed in place).
    // Without it they keep the values of the frame they were first drawn
    // with, apart from the alpha. Default true.
    bool     effectsLiveMeshes;
    // The game's blended ImageSpace state (flash, tint, blur, radial blur)
    // handed to the runtime as __fo4.imod.* game values for the
    // fo4_imagespace RemixFx effect (ImageSpaceBridge).
    // Default true (the values do nothing until the effect is on).
    bool     effectsImageSpaceValues;
    // [Effects] RadialBlur: the game's radial blur (explosions, hits, VATS,
    // scopes) in the fo4_imagespace effect. 0 = never. Live. Separate from
    // [GameSideOverrides] NoRadialBlur, which only skips the game's own
    // (hidden) raster pass.
    // A live mesh's scrolling picture is sent again once it moved this far on
    // the screen, in pixels of a 1080 line picture (effect_step.h). 0 = every
    // change. Default 0.5.
    float    effectsSkipBelowPixels;
    bool     effectsRadialBlur;
    // The game's colour look-up tables on the finished picture (GameLut, the
    // fo4_imagespace effect). Strength: 0 = off, 1 = the whole table.
    // Brightness: the share of the table's brightness change that is kept;
    // its colours always apply. Defaults true, 1, 0.25.
    bool     effectsColourTables;
    float    effectsColourTableStrength;
    float    effectsColourTableBrightness;
    // [Effects] LoadingFade: the fade to black around loading screens (doors,
    // fast travel, loading a save) on the path-traced picture (LoadingFade,
    // through the fo4_imagespace effect's fade). 0 = off, 1 = follow the
    // game's own fade (the plugin's own where the game's cannot be read),
    // 2 = always the plugin's own. LoadingFadeSeconds: the length of the
    // plugin's own fade out and in. Defaults 1, 0.4. Live.
    uint32_t effectsLoadingFade;
    float    effectsLoadingFadeSeconds;
    // Refraction shells as Remix distortion volumes (DistortionVolumes,
    // remixapi_SetDistortionVolumes; Remix API 1.9), with the shells'
    // refraction power times DistortionStrength. Default true.
    bool     effectsDistortion;
    float    effectsDistortionStrength;
    // Diagnostics: comma-separated shape-name substrings (case-insensitive)
    // whose effect-shader shapes are left out, to find which shape of an
    // effect draws what. Empty (default) = none.
    char     effectsSkipShapes[256];

    // [Diagnostics]
    bool diagEnabled;             // Master toggle for periodic diagnostic logging (default true)
    // [Diagnostics] BucketTransformDump: 0 = off; N = every 600 frames, log up
    // to N batched (GPU-instanced) buckets: member keys, source transforms,
    // and the base + per-instance transforms actually submitted.
    uint32_t bucketTransformDump;
    // [Diagnostics] PerfLogging: [PluginPerf]/[PluginPhase]/[PluginLocks]/[PluginApi] every
    // PerfLogIntervalFrames presents (percentiles), and [PluginSpike] for a frame over
    // max(PerfSpikeMs, 2 x median) or with more than PerfHookSpikeMs of plugin work in hkPresent.
    bool     perfLogging;
    uint32_t perfLogIntervalFrames;
    float    perfSpikeMs;
    float    perfHookSpikeMs;
    // [Diagnostics] StatusActiveStats (default 0): take the stats-only
    // full-map snapshot (SnapshotActiveDrawables) for the every-300-frame
    // "OnFrame status" line (active/isLod/fadedIn/... fields). It walks the
    // whole drawable map inside hkPresent (4-5 ms in dense scenes) for
    // numbers nothing acts on; off, those fields log as 0.
    bool     statusActiveStats;
    // [Diagnostics] StatsPanel (default 1): read-only "Statistics" section at
    // the top of the Remix dev menu's Host Settings tab -- measured game
    // raster (draws/dispatches that actually executed), raster gate, frame and
    // plugin CPU time, Remix submission, VRAM. Also installs the draw/dispatch
    // hooks while SuppressGameRaster is off so the raster is still measured.
    // Rows are registered at startup; the [RasterStat] warning runs with it.
    bool     statsPanel;
    // [Diagnostics] StatsRasterGpuTiming (default 1): D3D11 timestamp queries
    // around the game's executed scene draws (only issued while scene draws
    // execute, i.e. never while the raster is suppressed).
    bool     statsRasterGpuTiming;
    // [Diagnostics] NearbyDumpRadius (Beth units, default 0 = off) and
    // NearbyDumpIntervalFrames (default 600): every interval, walk the loaded
    // cells' scene graph around the player and log each non-hidden shape with
    // what the plugin did with it ([Nearby] lines): never captured, pending at
    // a resolver gate, tagged as LOD and hidden, hidden with its cell, or
    // submitted. Built for missing full-detail geometry (Diamond City walls,
    // the research notes).
    float    nearbyDumpRadius;
    uint32_t nearbyDumpIntervalFrames;
    // [Diagnostics] AlphaCensus (default 0; dev menu "Material census"):
    // catalogue every resolved material (FO4 flags, what is sent to Remix,
    // opaque verdict + reason; CSV on the "Log material census now" button)
    // and, for alpha-tested meshes, read the diffuse back (one fine mip,
    // async) to count alpha tests that can never fail and triangles that
    // touch only passing texels ([AlphaCensus] blocks; alpha_census.h).
    // Diagnostic only: nothing drawn changes. Live; off discards the census.
    bool     alphaCensus;
    // [Diagnostics] HookChainTest (default 0) and HookChainTestSite (default
    // Godrays_ApplyLighting): make that address-table site look as if another
    // mod hooked it, before (1 E9, 2 jmp [rip], 3 an unrecognised jump) or
    // after (4) the plugin's hook (hook_chain_probe.h). Read at startup.
    uint32_t hookChainTest;
    char     hookChainTestSite[64];

    // [SemanticCapture]
    bool semanticCaptureEnabled;  // [Phase 1A] Install BSLightingShaderProperty event-capture hook (default true)

    // Frames an UNRESOLVED drawable stays retry-eligible after the engine
    // last fired for it. The engine fires GetRenderPasses ~once per cell
    // attach (passes cached afterwards), and save-loads fire the destination
    // cell during the load screen when extraction can't succeed yet -- a
    // tight window permanently orphaned the player's own cell. 600 ~= 10s.
    uint32_t resolveRetryWindowFrames;

    // Redesign phase 1 (the research notes). Hook the
    // engine's BSGeometry destructor and release a drawable the frame the
    // engine destroys its geometry, instead of 18000 frames after it was
    // last drawn. The TTL stays as a long backstop. The hook is installed at
    // startup only when this is on; switching it off live stops the releases.
    // Default 1 since 2026-09-22 (verified in game). Also gates the
    // "Removed objects" check (RefreshSceneAttachLocked, src/removed_rules.h):
    // hide a static the engine stopped drawing when its reference was
    // disabled, deleted or had its 3D unloaded; culled objects stay.
    bool engineLifetime;

    // Redesign phase 2. A capture-hook fire for an object already tracked,
    // whose transform has not changed, updates a lock-free sighting table
    // instead of taking the drawable-map lock. New objects and moved objects
    // still take the locked path. Live. Default 1 since 2026-09-22.
    bool fastSightings;

    // [Culling]
    uint32_t cullingTextureLRUGraceFrames;   // Frames a texture can go un-drawn before sweep cascades owner meshes (default 600)
    uint32_t cullingTextureLRUSweepPeriod;   // Frames between sweep invocations (default 60)
    uint32_t cullingTextureBudgetMiB;        // Soft cap on materialTex VRAM (default 0 = disabled, TTL-only)
    uint32_t cullingMaterialLRUGraceFrames;  // Frames a material can go un-drawn before cascade-eviction (default 600)

    // Frames a worldspace LOD chunk can go un-fired before OnFrame stops
    // drawing it (0 = disabled). The engine calls GetRenderPasses every frame
    // for geometry that survives its culling, and it HIDES a LOD chunk when
    // the chunk's cells attach at full detail -- so a chunk that stopped
    // firing is one the engine stopped rendering. Drawing it anyway overlays
    // the low-poly shell on the streamed-in buildings ("LODs stay lowest
    // quality" report, 2026-07-02). When the engine shows the chunk again
    // (cells detach / camera turns back), it fires and reappears within a
    // frame or two. Only applies while the 3D scene is actively firing, so
    // pause menus don't age chunks out of the Remix view.
    uint32_t cullingLodChunkStaleFrames;     // default 30
    // Take the stale verdict above only while the chunk is on screen, and
    // hold the last on-screen verdict while it is off screen. The engine
    // also stops drawing chunks it view-culls; acting on that hid and
    // re-showed chunks (and rebuilt their BLASes) on every camera turn.
    // ([Culling] LodChunkStaleOnScreenOnly, default 1; 0 = old behaviour.)
    bool     cullingLodChunkStaleOnScreenOnly;
    // Residency from the engine's LOD state instead of its draws (redesign
    // phase 7). Tick reads, per chunk: still attached to its LOD level node
    // (level switches detach it), object-LOD leaf not app-culled (enable-
    // parent toggles), object LOD with every cell segment hidden (the
    // engine's per-cell hide once full-detail cells attach and fade in),
    // terrain whose whole footprint is inside the attached loaded grid, and
    // the player in an interior (all hidden). The verdict must hold for
    // LodChunkResidencyHysteresisFrames before the chunk flips. Replaces
    // the stale-fire filter (LodChunkStaleFrames / StaleOnScreenOnly); the
    // player-inside and far filters stay. ([Culling]
    // LodChunkResidencyFromEngine; 0 = the stale-fire filter.)
    bool     cullingLodChunkResidencyFromEngine;
    uint32_t cullingLodChunkResidencyHysteresisFrames;  // default 10
    float    cullingLodChunkFarExtentRatio;  // default 0 (off); skip LOD chunk when
                                             // box distance > extent * ratio
    // Engine-driven LOD residency (2026-09-23,
    // the research notes). A LOD chunk is in the Remix
    // scene exactly while the engine has it attached to its LOD tree and
    // does not hide it: app-cull anywhere on its chain (LOD roots in
    // interiors, the per-cell visibility table, enable-parent toggles),
    // detached by a level switch, every cell segment hidden (object LOD
    // under attached cells), terrain under the attached grid. No hysteresis,
    // no stale-fire, player-inside, far or frustum filter, no LOD parking,
    // no sighting TTL. Hidden = retained visibility off the same frame
    // (runtime keeps the BLAS, no rebuild). A destroyed chunk is hidden the
    // same frame too (not left visible until the batched destroy), and
    // releases are never deferred behind creates. Attached LOD the engine has
    // not drawn yet is found by walking the LOD tree, so it is resolved
    // before the camera turns to it. Full-detail statics follow their cell:
    // hidden while their cell's 3D sits detached in the cell buffer.
    // Supersedes LodChunkResidencyFromEngine and the stale settings.
    // ([Culling] LodEngineResidency, default 1; 0 = the settings above.)
    bool     cullingLodEngineResidency;
    // Make-before-break for LOD replaced by something the plugin has not
    // resolved yet (the children of a level switch, the full-detail objects
    // of a cell that just attached): the chunk stays until nothing the
    // engine draws inside its footprint is waiting to resolve, at most this
    // many frames. Gameplay hides never wait. 0 = hide the frame the engine
    // does. ([Culling] LodReplacementHoldFrames, default 90.)
    uint32_t cullingLodReplacementHoldFrames;
    // The full-detail half of LodEngineResidency, separately switchable:
    // statics whose cell's 3D left the world (detached into the cell buffer,
    // or app-culled) are hidden the frame Tick reads it and shown when the
    // cell re-attaches; destroyed ones already leave via EngineLifetime.
    // ([Culling] FullDetailFollowsCell, default 1; needs LodEngineResidency.)
    bool     cullingFullDetailFollowsCell;
    // "Never draw what the engine is not drawing" for LOD: a chunk the engine
    // shows by every state the plugin reads, but has not drawn for this many
    // frames while inside the view, is hidden by something not modelled
    // (occlusion, a child worldspace's LOD rules, large references) and is
    // hidden too; the verdict is taken only on screen and held off screen,
    // so turning the camera never flips it. A chunk the engine has never
    // drawn (found by the LOD tree walk) stays hidden until it does.
    // ([Culling] LodNotDrawnFrames, default 10; 0 = off.)
    uint32_t cullingLodNotDrawnFrames;
    // Loaded-area cut: object LOD that hides none of its per-cell segments
    // (child worldspaces never hide them) loses the triangles whose
    // world-XY centroid lies inside the loaded area, and a block wholly
    // inside is hidden. The engine draws those there, buried in full detail
    // in raster. The loaded area is the engine's LOD-land drop rectangle
    // (0x143E475E4) while it is fresh; where the engine publishes none, or
    // a stale one, while cells are attached, the loaded cell area (TES
    // centre +- uGridsToLoad/2 cells) stands in, and terrain LOD follows it
    // too. Object LOD with a segment hidden follows its segments.
    // ([Culling] LodCoverLoadedArea, default 1.)
    bool     cullingLodCoverLoadedArea;
    // Interiors show no worldspace LOD. Some interiors (Museum of Freedom)
    // have the engine draw the exterior's LOD tree, moved and rotated into the
    // interior's frame under a depth-cleared node, as a backdrop seen through
    // the windows. In raster it sits behind everything; a path tracer treats
    // it as real geometry, so terrain cuts through the rooms. While the player
    // is in an interior every LOD entry (terrain, objects, water) is hidden
    // and the LOD tree is not seeded; entering or leaving an interior also
    // releases the LOD entries of the previous frame of reference, as a
    // worldspace change does. Needs LodEngineResidency or
    // LodChunkResidencyFromEngine. ([Culling] InteriorHidesLod, default 1.)
    bool     cullingInteriorHidesLod;
    // LOD footprint follows the leaf: a LOD entry whose leaf now sits
    // somewhere else than when its mesh was built (the engine moved the LOD
    // tree, e.g. back out of an interior's backdrop frame) is released and
    // re-resolved, so its footprint, loaded-grid test and loaded-area cut come
    // from where it is now. Exteriors only. Needs LodEngineResidency.
    // ([Culling] LodFollowsMoves, default 1.)
    bool     cullingLodFollowsMoves;

    // VRAM-pressure force-eviction (2026-07-20). The drawable TTL
    // (kTTLFrames=18000, ~5 min) never fires on a cross-country run, so
    // drawables pin materials pin textures until the driver budget cliff
    // (Sanctuary->Concord: 13.5/14.7 GiB, 1 fps). When process-local VRAM
    // usage exceeds ForceEvictVramPct% of the DXGI budget, Tick's sweep
    // force-evicts the oldest-seen submitted drawables (min age 300 frames,
    // ForceEvictPerSweep per sweep) so the LRU cascade can reclaim.
    uint32_t cullingForceEvictVramPct;       // default 0 = off (was 88; it evicts still-loaded objects under EngineLifetime)
    // Frames an object the engine unloaded (cell detached, reference disabled or
    // 3D unloaded) but keeps in its cell buffer may go undrawn before its Remix
    // resources are released ([Culling] ReleaseUnloadedFrames, default 600; 0 = off).
    uint32_t cullingReleaseUnloadedFrames;
    // In an interior, release only objects the engine unloaded (reference
    // disabled or deleted, 3D unloaded, cell no longer attached). Geometry the
    // engine view-culls there (rooms, portals, previs: app-culled nodes, room
    // nodes outside the world root) stays until the cell unloads.
    // ([Culling] InteriorKeepUntilUnload, default 1; 0 = the exterior rules.)
    bool     cullingInteriorKeepUntilUnload;
    // Register objects around the player that the engine has loaded but not
    // drawn yet, up to this distance (Beth units): walls behind the camera
    // after a load. ([Culling] SeedNearbyRadius, default 6000; 0 = off.)
    float    cullingSeedNearbyRadius;
    // Interiors with rooms and portals: also walk the rooms of the cell's
    // portal graph, the ones the game culls because the player cannot see
    // them included. Rooms do not hang under the cell root, so the walk above
    // never met them and they appeared only once the player walked into them.
    // ([Culling] SeedInteriorRooms, default 1; needs SeedNearbyRadius > 0.)
    bool     cullingSeedInteriorRooms;
    // Interiors: the walk covers the whole cell instead of SeedNearbyRadius
    // around the player. ([Culling] SeedInteriorWholeCell, default 1.)
    bool     cullingSeedInteriorWholeCell;
    uint32_t cullingForceEvictPerSweep;      // default 512

    // Tier-1 view-based parking (2026-07-20 rework): at this softer
    // threshold, submitted drawables behind the camera and farther than
    // ForceEvictBehindDistance are PARKED (Remix resources released, entry
    // kept + resolver-skipped) furthest-first, before the oldest-first
    // fallback above ever fires. Un-parks on view re-entry or when usage
    // drops 5 points below the threshold.
    // Default 0 (off) since 2026-09-22: with the shared device, retained
    // instances kept when culled and the loading-screen reset, parking mostly
    // released what was behind the camera and rebuilt it on the turn back.
    // ForceEvictVramPct stays as the out-of-memory net.
    uint32_t cullingForceEvictViewPct;
    float    cullingForceEvictBehindDistance; // game units, default 8000 (~2 cells)
    // Behind-camera drawables beyond THIS distance park unconditionally --
    // no VRAM threshold. Ultra-far restores are rare and visually invisible
    // (tiny on screen, horizon covered by LOD chunks), so keeping them
    // resident buys nothing. 0 = off.
    float    cullingForceEvictAlwaysBehindDistance; // game units, default 0 (off; was 40000)
    // Worldspace LOD chunks park unconditionally when behind the camera
    // beyond THIS distance (0 = off). Chunks are multi-cell meshes with no
    // per-entry extent in the capture map, so "behind" additionally requires
    // the chunk ORIGIN to sit a fixed slack (~5 cells, internal constant)
    // past the camera plane -- a plain hemisphere test would despawn chunks
    // whose far edge still reaches into peripheral view.
    // DEFAULT OFF (field verdict 2026-07-20: turn-around horizon re-stream
    // is visually detrimental) -- an opt-in VRAM lever for low-end cards;
    // 12000 is the recommended on-value.
    float    cullingForceEvictLodBehindDistance; // game units, default 0 (off)

    // Frustum culling (2026-07-21). OnFrame skips DrawInstance for
    // drawables whose world-space AABB (mesh-local bounds x live transform)
    // sits fully outside a margin-expanded view frustum AND beyond
    // FrustumKeepRadius of the camera. Path-tracer-aware: everything within
    // the keep radius renders regardless of view direction, so nearby
    // off-screen geometry still contributes shadows/reflections/GI. Skipped
    // drawables keep all Remix handles warm (nothing released -- distinct
    // from the parking tiers above); the win is a smaller TLAS and fewer
    // BLAS builds. Multi-member GPU-instanced buckets skip all-or-nothing
    // so the runtime's batched-draw identity hash never churns.
    bool     cullingFrustumEnabled;      // default true
    float    cullingFrustumKeepRadius;   // game units, default 4096 (1 cell)
    // Guard band added to each frustum half-angle for the cull boundary;
    // re-entry tests at half this margin (angular hysteresis, so edge
    // jitter can't flap the decision). Raise if reflective surfaces show
    // popping at the screen edge.
    float    cullingFrustumFovMarginDeg; // default 12
    // LOD chunks are exempt by default: they ARE the horizon in
    // reflections (water especially), and the far cull + parking tiers
    // already bound their cost. Opt-in for max TLAS savings.
    bool     cullingFrustumLodChunks;    // default false

    // Occlusion culling (2026-07-21). The engine still issues every scene
    // draw each frame (we swallow them at the D3D11 hooks after observing),
    // and FO4's previs occlusion is CPU-side, so the surviving draw stream
    // is the engine's per-frame visibility verdict. OnFrame skips a
    // drawable whose captured engine index-buffer key was drawn recently
    // then went stale (occluded or engine-frustum-culled), reusing the
    // frustum keep radius so nearby geometry is never occlusion-culled.
    // Fail-safe: a drawable whose key was never observed (convention
    // mismatch, unhooked draw path, merge-baked mesh) stays exempt, so the
    // filter can only ever under-cull. Shares the frustum's exemptions +
    // keep radius + all-or-nothing bucket skip.
    bool     cullingOcclusionEnabled;    // default true
    // Frames a geometry's engine draw must be absent before its bucket is
    // culled. Higher = more conservative (later cull, less flicker risk on
    // brief occlusions); lower = more aggressive.
    uint32_t cullingOcclusionStaleFrames;  // default 30 (~0.5s @60fps)
    // Scene-active floor: a real gameplay frame draws at least this many
    // distinct index buffers. Below it (menus, load screens, UI-only, hook
    // not yet warm) the draw map is not a trustworthy verdict and occlusion
    // is suspended for the frame so nothing mass-culls.
    uint32_t cullingOcclusionMinSceneDraws; // default 500

    // Hierarchical-Z per-item occlusion (2026-07-21). A CPU software depth
    // rasterizer (src/hzb_occlusion) renders large STATIC occluders into a
    // small Hi-Z buffer each frame; a drawable whose world AABB is confidently
    // behind that buffer for HzbCullDelayFrames consecutive frames is culled.
    // This catches items individually hidden behind a wall INSIDE a cell that
    // the engine's cell-granular previs still draws (the case draw-stream
    // occlusion can't). Default OFF -- opt-in, field-unvalidated.
    //
    // NEVER-FALSE-CULL is structural: occluders are only meshes proven static
    // (never seen in the per-frame dirty-pose set + aged past MinAgeFrames),
    // opaque (alpha-test/blend excluded so foliage/fence holes are never
    // treated as solid), and the buffer under-claims coverage at silhouettes
    // (max-reduced pyramid). An AABB near the camera (inside the shared
    // frustum keep radius) or crossing the near plane is never culled.
    bool     cullingHzbEnabled;          // "HzbCull", default false
    uint32_t cullingHzbWidth;            // "HzbWidth", default 256
    uint32_t cullingHzbHeight;           // "HzbHeight", default 144
    // Geometry within this distance of the camera is never Hi-Z-culled. MUCH
    // smaller than the frustum keep radius on purpose: the frustum radius (4096)
    // exists so off-screen-but-near geometry still shows in reflections/GI, but
    // geometry behind a SOLID occluder is hidden from those secondary rays too,
    // so occlusion can safely cull far closer to the camera. This is the primary
    // effectiveness knob -- at 8192 almost everything indoors was exempt and
    // kept rendering. Lower for more aggressive culling; raise if near geometry
    // pops in reflections.
    float    cullingHzbKeepRadius;       // "HzbKeepRadius", default 1024
    // Min world-AABB largest dimension (game units) for a mesh to be trusted as
    // an occluder. Small props make poor occluders and cost raster time.
    float    cullingHzbOccluderMinSize;  // "HzbOccluderMinSize", default 512
    // Consecutive fully-occluded frames before a drawable is actually culled;
    // reset to 0 the instant it reads visible (instant un-cull). Absorbs the
    // 1-frame transient when a static begins moving. Higher = safer/later.
    uint32_t cullingHzbCullDelayFrames;  // "HzbCullDelayFrames", default 10
    // Extra depth cushion (normalized-linear [0,1]) an occludee's nearest point
    // must clear beyond the occluder before it counts as behind. 0 disables.
    float    cullingHzbDepthMargin;      // "HzbDepthMargin", default 0.002
    // Frames a submitted drawable must exist (and stay un-animated) before it is
    // eligible as an occluder -- gives engine controllers time to reveal an
    // animated static before it is ever trusted static.
    uint32_t cullingHzbOccluderMinAge;   // "HzbOccluderMinAgeFrames", default 30
    // Cost bounds per rebuild: at most this many occluders (nearest first) and
    // at most this many total triangles rasterized.
    uint32_t cullingHzbMaxOccluders;     // "HzbMaxOccluders", default 256
    uint32_t cullingHzbMaxTris;          // "HzbMaxTris", default 200000
    // Rebuild the Hi-Z every N frames (the buffer is reused between rebuilds).
    // Occluder POSITIONS reuse exactly (occluders are proven static), but the
    // buffer also bakes the BUILD-frame camera, so during camera motion the
    // test runs against a 1..N-frame-old view -- a geometry emerging from
    // behind a wall as you turn can read occluded for a few frames. That is the
    // same corner-turn pop-in the draw-stream occlusion has; it self-resolves
    // on the next rebuild. Keep HzbCullDelayFrames > HzbRebuildInterval so the
    // stale window can never commit a cull on its own. Lower N = fresher view.
    uint32_t cullingHzbRebuildInterval;  // "HzbRebuildInterval", default 2

    // [Materials]
    // Spec-gloss -> metal-rough conversion for FO4 environment-mapped
    // materials (2026-07-02, take 2). FO4 authors metal albedo near-black;
    // the vanilla look comes from kSpecularColor/fSpecularColorScale + an
    // env map, neither of which the path tracer replicates -- untreated
    // kType_Envmap materials (power-armor stands, picket-fence LODs, street
    // lamps) render as black voids. When enabled, kType_Envmap materials get
    // metallic/roughness constants derived from the material's fSmoothness
    // scalar and a hue-preserving luminance floor on the diffuse albedo.
    // In-game verification (2026-07-02): the albedo luminance floor is what
    // recovers the black objects; the metallic/roughness constants did NOT
    // help (a metal takes F0 from albedo, so floor-lifted albedo * high
    // metallic still reads near-black -- the metallic constant fights the
    // floor). They are therefore opt-in, default OFF.
    bool  metalConversionEnabled;   // master toggle: classification + albedo floor (default true)
    bool  wetFilmOverlays;          // blended envmap decals are clear water films (default true)
    // Submit the eye "wet" shell (MaleEyesHumanWet / FemaleEyesHumanWet).
    // Default OFF: it is a raster-era near-transparent envmap highlight whose
    // diffuse is a flat grey swatch, and as an ordinary path-traced surface it
    // just films over the iris. Remix gets the corneal highlight from the
    // eyeball's own specular instead.
    bool  eyeWetOverlay;            // (default false)
    // [Skin] character subsurface scattering (2026-09-26, the research notes).
    // Skin, interior flesh and eyeballs get Remix's diffusion-profile SSS
    // (remixapi_MaterialInfoOpaqueSubsurfaceEXT) with the albedo bound as the
    // transmittance texture; the EyesHumanWet shell becomes a thin-walled
    // translucent cornea. Radius scales are in Remix SSS units, which assume
    // 1 world unit = 1 cm (SSS_METERS_UNIT, rtx.sceneScale ignored): the
    // defaults are the calibrated centimetre values x 0.7 because one FO4
    // unit is 1.4286 cm (70 units = 1 m). Read at resolve.
    bool  skinEnabled;              // master switch (default false until A/B'd)
    bool  skinSeamFix;              // push rtx.subsurface.acceptAnySubsurfaceHit while enabled (default true)
    bool  skinIncludeCreatures;     // feral ghoul / super mutant bodies by name (default true)
    bool  skinCornea;               // submit EyesHumanWet as a translucent cornea; eyeball goes matte (default true)
    float skinRadiusMultiplier;     // global multiplier on the three radius scales (default 1.0)
    float skinRadiusScale;          // skin (default 15.4 = 22 x 0.7, ~2.2 mm red scatter)
    float skinFleshRadiusScale;     // mouth / teeth / tongue (default 4.2 = 6 x 0.7)
    float skinEyeRadiusScale;       // eyeball (default 1.05 = 1.5 x 0.7)
    float skinRadiusColor[3];       // per-channel scatter distance (default 1, 0.4, 0.2)
    float skinMaxSampleRadius;      // subsurface_max_sample_radius in metres, 0..1 (default 0.142857 = 10 units at sceneScale 0.7; must be > 0)
    float skinCorneaThickness;      // thin-wall thickness, FO4 units (default 0.028 = 0.04 cm)
    float skinCorneaIor;            // (default 1.4)
    // [Displacement] height maps for the runtime's parallax displacement
    // (heightmaps.h). Depths are Remix displace_in / displace_out: a ratio of
    // the texture's world width (0.05 = a texture shown 1 m wide is at most
    // 5 cm deep). Height 1 is the surface when DisplaceOut is 0. Read at resolve.
    bool  heightmapsEnabled;        // master switch (default true; nothing changes without height maps)
    bool  heightmapSidecars;        // <diffuse base>_h.dds next to the diffuse (default true)
    bool  heightmapMaterialSlots;   // parallax material height, BGSM displacement, texture set slot 3 (default true)
    bool  heightmapLogMaterials;    // log texture set slots and BGSM texture lists (default false)
    float displaceIn;               // inward depth (default 0.05, the Remix material default)
    float displaceOut;              // outward height (default 0)
    bool  metalMetallicEnabled;    // apply derived metallicConstant (default false)
    bool  metalRoughnessEnabled;    // apply derived roughnessConstant (default false)
    float metalMetallic;            // metallic at fSmoothness=1; scaled down to 0.2x of this at fSmoothness=0 (default 0.85)
    float metalAlbedoLumFloor;      // 0..1 minimum diffuse luminance, hue-preserving lift below it (default 0.25)
    float metalMinRoughness;        // floor on (1 - fSmoothness) so metals aren't mirrors (default 0.15)
    bool  roughnessMapsEnabled;     // extract _s.dds -> per-pixel roughness maps (default true; off = roughnessConstant fallback)
    float roughnessMapFloor;        // 0..1 floor on _s.dds-derived per-pixel roughness (default 0.15; decals clamp at >= 0.3)
    // Material-aware roughness (2026-09-27). FO4 shades gloss = _s.G x the
    // material's fSmoothness and specular = _s.R x kSpecularColor x
    // fSpecularColorScale; Remix only reads 1 - G and always reflects ~4%
    // Fresnel, so a G=1 map on a fSmoothness 0.3 concrete was a mirror.
    // On: the per-material roughness floor becomes 1 - fSmoothness, raised
    // toward SpecAwareRoughMax as the material's specular level (spec mult
    // x max(spec colour)) falls below SpecAwareLevelThreshold. Per-pixel R
    // cannot be folded in without a runtime change (the _s map is imported
    // zero-copy); the floor is exact for flat-G maps (the failing ones).
    bool  specAwareRoughness;       // (default true)
    float specAwareLevelThreshold;  // spec level below which roughness rises (default 0.5)
    float specAwareRoughMax;        // roughness floor at spec level 0 (default 1.0)
    float specAwareCurve;           // exponent on the (1 - level/threshold) ramp (default 1.0)
    // With a runtime reporting spec/gloss version >= 2: evaluate per texel
    // (G x smoothness, and the ramp on _s red x spec level) instead of the
    // material floor. Linear ramp. Older runtimes keep the floor. (default true)
    bool  specAwarePerTexel;
    float specAwareGlossExponent;   // per texel: smoothness = (G x smoothness)^this; >1 = rougher (default 1.0)
    // Fold isDecal into the material cache key (bug fix, default true).
    bool  decalMaterialKey;
    // Missing _s slots hold an engine DefaultTexture_* singleton (White:
    // G=1 and R=1, i.e. a mirror and, with SpecMetalMode, full metal). Treat
    // them as no map (NoSpecMapRoughness). Terrain LOD (BSLightingShader-
    // MaterialLODLandscape) has no _s at all and never shades specular in
    // game; it always takes LodLandRoughness. Both plain bug fixes, default on.
    bool  ignoreDefaultSpecMap;     // (default true)
    float noSpecMapRoughness;       // roughness constant without an _s map (default 0.8)
    bool  lodLandRough;             // (default true)
    float lodLandRoughness;         // (default 0.9)
    // FO4 _s maps: R = specular level, G = gloss (smoothness), B unused.
    // SpecGlossNative: hand the _s map to the runtime untouched and declare
    // it spec/gloss on the material (remixapi_MaterialInfoOpaqueSpecGlossEXT);
    // the shader reads roughness = 1 - G and (optionally) metalness from R.
    // Needs a runtime exporting remixapi_GetSpecGlossMaterialVersion; with an
    // older runtime, or 0 here, the _s map is converted to a roughness map.
    bool  specGlossNative;          // (default true)
    // GpuTint: skin/hair tints go on the material (remixapi_MaterialInfo-
    // OpaqueAlbedoTintEXT) instead of being baked into the diffuse on the
    // CPU, so the untinted diffuse can take the GPU import path and is shared
    // by every tint. Needs a runtime exporting
    // remixapi_GetMaterialAlbedoTintVersion; otherwise (or 0 here) the CPU
    // bake is used as before. Palette-remap and luminance-floor diffuses keep
    // the CPU path either way.
    bool  gpuTint;                  // (default true)
    // SkinTintGain: linear factor on top of kTintColor for SkinTint
    // materials, whose textures are authored at about half the brightness
    // the game draws them. 1 = plain multiply.
    float skinTintGain;             // (default 2; used when SkinTintSoftLight is 0)
    // SkinTintSoftLight: the tint as a soft light over the texture, linearised
    // at the skin textures' average (desaturates and brightens to match faces).
    bool  skinTintSoftLight;        // (default true)
    // DielectricSpecular: non-metal texels of materials with an _s map get
    // F0 = DielectricSpecularScale x specular colour (linear) x specular mult
    // x the _s red channel, instead of Remix's fixed 0.04 (runtime 1.10,
    // remixapi_MaterialInfoDielectricSpecularEXT). Faces, skin and eyes keep 0.04.
    bool  dielectricSpecular;       // (default true)
    float dielectricSpecularScale;  // (default 0.6)
    // DielectricSpecularDirectOnly: materials without an environment map keep
    // the F0 for light highlights only (runtime revision 2).
    bool  dielectricSpecularDirectOnly; // (default true)
    // SpecularFollowsMaterial: every lit material gets the game's specular
    // level as F0, also without an _s map (0 when its shader has specular
    // off), and the runtime scales the grazing reflection by it
    // (rtx.opaqueMaterial.grazingFollowsBaseReflectivity).
    bool  specularFollowsMaterial;  // (default true)
    // Terrain's lowest specular level (the _s red channel of the layer bake,
    // and the level of LOD terrain), so the ground keeps some reflection.
    float specularFollowsMaterialTerrainFloor; // (default 0.25)
    // SpecularOcclusion: sends a per-class specular occlusion constant
    // (remixapi_MaterialInfoSpecularOcclusionEXT, runtime 1.11) and turns on
    // rtx.specularOcclusion.enable. 1 = no occlusion for that class.
    bool  specularOcclusion;        // (default true)
    float specularOcclusionTerrain; // (default 0.6)
    float specularOcclusionFoliage; // (default 0.8)
    float specularOcclusionOther;   // (default 1)
    // Material table (material_layers.h, MATERIAL-TABLE-PLAN.md): every
    // opaque lit material opts in to the runtime's energy-conserving BSDF
    // (remixapi_MaterialInfoOpenPbrEXT) and takes the coat, fuzz and other
    // OpenPBR values its class in Data\FO4Remix\Materials\*.txt gives it.
    // Off = no OpenPBR struct, materials as before.
    bool  materialTable;            // [Materials] MaterialTable (default true)
    bool  materialTableFallback;    // [Materials] MaterialTableFallback: smoothness classifier for unmatched materials (default true)
    // Off = every surface gets the plain material: no coat, fuzz, metal tint or rough diffuse. What rules in the player's own
    // files say still counts.
    bool  surfaceLayers;            // [Materials] SurfaceLayers (default true)
    float diffuseRoughness;         // [Materials] DiffuseRoughness: how much of the game's roughness the diffuse light takes (default 1)
    bool  materialTableLog;         // [Materials] MaterialTableLog: one [MatTable] line per new material (default false)
    // Hair colour from the NPC (2026-09-23 facial-hair fix). Hair, beards and
    // brows have grayscale diffuses coloured through the shared HairColor
    // gradient LUT: the engine writes the NPC's hair-colour remapping index
    // into the material's fLookupScale (PrepareHeadPartForShaders) and draws
    // them with the grayscale-to-palette technique, so they take the
    // plugin's palette path. Hair outside that technique stays untinted.
    // The old sink, pEmissiveColor, is zero on every hair shape (runs 20/21)
    // and painted all hair black. Off = the old pEmissiveColor tint.
    // ([Materials] HairColorFromNpc, default true.)
    bool  hairColorFromNpc;
    // Palette vertex alpha (2026-09-23 "inverted beards" fix). Every
    // grayscale-to-palette pixel shader multiplies the diffuse alpha by the
    // vertex-colour alpha before the alpha test and blend (Shaders011.fxp,
    // e.g. technique 0x04001103: discard if t0.a * v.a < ref). Hair and beard
    // cards fade their strand tips and edges to vertex alpha 0; the plugin
    // dropped the whole colour stream on palette meshes, so those edges drew
    // solid and filled the gaps between strands. On = the vertex alpha rides
    // on the vertex colour (RGB stays white) and the instance modulates the
    // texture alpha with it. ([Materials] PaletteVertexAlpha, default true.)
    bool  paletteVertexAlpha;
    // Each part of a palette mesh takes the palette row of its own vertices
    // (palette_row_groups.h), as the game's shader does. Off = the whole mesh
    // takes its most common row. ([Materials] PaletteRowsPerPart, default true.)
    bool  paletteRowsPerPart;
    bool  litVertexAlpha;          // [Materials] LitVertexAlpha
    char  litVertexAlphaMaterials[256];  // [Materials] LitVertexAlphaMaterials
    // Blended hair shading (2026-09-23). Blended hair palette permutations
    // (technique bits 0x20000 Hair + 0x8000, e.g. PS 0x04028003: hairlines,
    // HairTint beards, hair parts) scale the palette colour by the linear
    // gray: albedo = LUT(u, v) * 1.8 * diffuse.g. The plugin used the plain
    // palette colour, which left the dark gaps between strands mid-gray.
    // ([Materials] HairBlendShade, default true.)
    bool  hairBlendShade;
    // Hair cards. Hair, beards, brows and hairlines that are alpha tested or
    // blended, and not decals, go to the runtime as cutouts tagged
    // REMIXAPI_INSTANCE_CATEGORY_BIT_HAIR_CARDS (top mip, both faces). A
    // blended one drops its blend and cuts at alpha 128, or its own higher
    // test; the runtime would trace it as stochastic alpha, which shows
    // layered strands as dark patches. ([Materials] HairCards, default true.)
    bool  hairCards;
    // Translucent glass (glass.h). Effect-shader glass panes, bottles and
    // windshields go to the runtime as thin-walled translucent materials
    // instead of alpha-blended cards. ([Materials] TranslucentGlass.)
    bool  translucentGlass;
    // [Glass] classifier limits and material (glass.h).
    float glassOpacityMax;          // facing opacity above this is frosted (default 0.85)
    float glassOpacityMaxNamed;     // the same with a glass name (default 0.95)
    float glassEmitMaxAdditive;     // additive: what the layer adds (color x texture x vertex color x scale x alpha) above this is a light (1.2)
    float glassEmitMaxBlend;        // alpha blend: the same test (1.5)
    float glassCutoutMax;           // alpha-test cut-out share above this has holes (0.10)
    float glassIor;                 // refractive index (1.5)
    bool  glassDirtyTextures;       // glass with a dirt/grime texture keeps it as old glass (default true)
    bool  glassDirtLayer;           // dirty glass: the dirt is a lit diffuse layer, not a tint (default true)
    float glassDirtStrength;        // dirty glass: 1 = the game's dirt opacity (panes: 2x texture alpha), 0..8 (default 1)
    bool  glassLog;                 // [Glass] lines for rejected candidates too
    // Runtime-generated FaceGen textures (2026-09-27 black-face fix). NPCs
    // without baked FaceGen get their face textures composited by the engine
    // (BSFaceGenManager); each NPC's material holds its own NiTextures named
    // FaceCustomizationDiffuse / Normals / SmoothSpec (no path). The texture
    // key was the name, so every such NPC shared one texture (and the disk
    // cache kept it across sessions). On: textures with an engine-made name
    // (no path separator, no extension) key by their D3D11 resource and by
    // the engine's completion stamp (hook on the per-geometry finish,
    // 0x1406F3DF0), are imported only after the engine finished them, skip
    // the disk cache, and a head is re-resolved when the engine rewrites its
    // face textures. ([Materials] FaceGenRuntimeTextures, default true.)
    bool  faceGenRuntimeTextures;
    // Lighting materials draw with their UV transform (texCoordScale /
    // texCoordOffset from the BGSM or NIF), as the game's vertex shader does.
    // ([Materials] MaterialUvTransform, default true.)
    bool  materialUvTransform;
    // Decal fix (2026-09-23 glowing-decals fix). Lighting-shader decals
    // (SLSF1 Decal bit 26 or Dynamic_Decal bit 27): no emissive colour unless
    // the material has a glow map, blend modes the runtime would read as
    // emissive (additive / premultiplied) mapped to plain alpha or colour
    // blending, alpha-tested decals blended so the runtime layers them as
    // decals, and vertex alpha honoured when the shader uses it.
    // ([Materials] DecalFix, default true.)
    bool  decalFix;
    // [Decals] Enabled, MaxShown: the decals the game projects onto surfaces (blood, bullet holes, scorch marks; placed
    // puddles, moss, rust, stains, leaves), cut from the surfaces and sent as thin decals (projected_decals.h).
    bool  projectedDecals;          // default true
    uint32_t projectedDecalsMax;    // how many at one time, nearest first (default 1500)
    // [Materials] DecalFix parts (2026-09-26: holes under decals with the
    // whole fix on). Each applies only while DecalFix is on.
    bool  decalDynamicFlag;     // Dynamic_Decal (bit 27) alone marks a decal
    bool  decalAlphaTestBlend;  // alpha-tested-only decals become blended
    bool  decalBlendRemap;      // additive/premultiplied -> plain blending
    bool  decalStripEmissive;   // no emission without a glow map; stain cards (effect decals) do not emit
    bool  decalVertexAlpha;     // vertex alpha fades the decal
    // [Materials] DecalSolidSurfaces (2026-12-16, src/decal_solid.h): a
    // decal-flagged lighting shape the game draws fully opaque (no blend, no
    // alpha test that can cut) is a ground/foundation mesh and is sent as
    // solid geometry, not as a decal. Independent of DecalFix. Default true.
    bool  decalSolidSurfaces;
    // [Materials] SeparatePlates (2026-12-28, src/plate_order.h): plates of one mesh that
    // face opposite ways and lie in almost one plane are moved a hair apart, so that the
    // back never lies in front of the front. Default true.
    bool  separatePlates;
    // Converted path only: reproduce the pre-2026-09 channel choice (gloss
    // from G for BC5 but 1 - R, i.e. the SPECULAR channel, for every other
    // format). A/B switch; default false = gloss from G for all formats.
    bool  specMapLegacyChannels;    // (default false)
    // Per-pixel metalness from the _s red (specular) channel. Needs
    // SpecGlossNative and a runtime that supports it.
    //   0 = off, 1 = kType_Envmap materials only (not "..._Dielectric"
    //   cubemaps), 2 = every material with an _s map.
    uint32_t specMetalMode;         // (default 1)
    // Palette materials: gloss x the palette's alpha (palette_gloss.h).
    //   0 = off, 1 = kType_Envmap materials only, 2 = every palette material.
    uint32_t paletteGloss;          // (default 1)
    float specMetalStrength;        // max metalness (default 1.0)
    float specMetalLow;             // spec level (gamma, x spec colour) where metal starts (default 0.33)
    float specMetalHigh;            // spec level where it is fully metal (default 0.67)
    float specMetalAlbedoLumMax;    // albedo luminance (gamma) above which a texel stays dielectric; >= 1 = no gate (default 0.6)
    bool  specMetalUseSpecColor;    // metal texels take spec * kSpecularColor as albedo (default true)
    bool  specMetalEnvScale;        // reflection strength (fEnvmapScale above 1) raises the spec level (default true)
    float specMetalTintSaturation;  // how much of kSpecularColor's hue metal reflections take (default 0.25)
    bool  specMetalSkipDielectricEnv; // envmap materials with a "Dielectric" cubemap are not metal (default true)
    // Gloss band of spec-metal texels (runtime rtx.opaqueMaterial.specularMetalGlossLow/High): a metal
    // texel whose _s green is at or below Low is a non-metal (dirt), at or above High full metal.
    // Off while High <= Low (default 0 / 0).
    float specMetalDirtGlossLow;
    float specMetalDirtGlossHigh;
    // Re-capture-on-approach (2026-07-08): FO4 streams textures progressively,
    // so an object first resolved at distance captures a reduced mip and the
    // name-keyed texture cache locks that blurry version for the session. When
    // on, the Tick polls each submitted lighting drawable's live diffuse
    // resolution (~every 128 frames) and, when the engine has streamed a
    // sharper mip in, releases + re-resolves it for the full-res texture.
    // DEFAULT OFF: the release+re-resolve churn causes lag spikes while moving,
    // and the win is a progressive sharpen rather than immediate. Opt-in.
    bool  textureUpgradeOnApproach; // default false
    // In-place texture upgrade (pipeline redesign phase 3): a GPU-imported
    // texture is keyed by its engine identity (texture name + slot/post-
    // process/view format/encoding/mip cap), not by the D3D11 resource. When
    // the NiTexture's backing resource changes (streamed mip upgrade or
    // downgrade), the existing Remix handle is re-pointed at the new resource
    // with remixapi_ReplaceD3D11TextureEx: same hash, same material, no
    // release/re-resolve. The Tick polls submitted lighting drawables
    // (~every 128 frames) for such swaps. Needs the runtime export; without
    // it (or 0 here) imports keep the per-resource identity key as before.
    bool  inPlaceTextureUpgrade;    // default false
    // Streamed texture upgrade ([Materials] TextureStreamUpgrade, 2026-09-28):
    // event-driven replacement for TextureUpgradeOnApproach. Every texture the
    // plugin captured is tracked with the engine texture it came from and the
    // D3D11 resource it was captured from. A round-robin Tick scan notices
    // when the engine swaps a LARGER resource in behind that texture (its
    // streamer finished a sharper mip set) and upgrades only that texture:
    // GPU imports are re-pointed in place (implies InPlaceTextureUpgrade);
    // CPU-decoded textures are read back + converted on the decode workers,
    // wrapped in an immutable D3D11 texture and swapped into the existing
    // Remix handle with remixapi_ReplaceD3D11TextureEx. No geometry, material
    // or instance is released or re-resolved. Needs the runtime export.
    bool     textureStreamUpgrade;        // default false
    uint32_t textureStreamUpgradeMiB;     // default 16: source bytes started per frame
    float    textureStreamUpgradeMs;      // default 0.5: game-thread ms per frame
    uint32_t textureStreamReleaseFrames;  // default 300: frames before Remix follows a same-size or smaller resource
    bool     keepSharpCutouts;            // default true: cutout diffuses never follow a smaller resource
    // Per-instance materials (pipeline redesign phase 5): plain static,
    // non-merged, non-skinned drawables key their mesh by geometry content
    // only, and each instance passes its material through
    // remixapi_InstanceInfoMaterialOverrideEXT. One mesh (and one runtime
    // geometry copy + BLAS) then serves every material variant. Merged /
    // precombined shapes, skinned meshes, water and material-less meshes keep
    // the (geometry, material) key. Needs the runtime export
    // remixapi_GetInstanceMaterialOverrideVersion; without it (or 0 here)
    // everything keeps the old key. Applies to drawables submitted after a
    // change.
    bool  perInstanceMaterial;      // default false

    // [Camera]
    // FOV source for the Remix camera (2026-07-03). Default true: read the
    // live NiCamera view frustum (exact vertical FOV + aspect + near/far,
    // tracks ADS zoom and FOV mods), falling back to fDefaultWorldFov
    // converted horizontal->vertical at 16:9. False restores the legacy
    // behavior of passing fDefaultWorldFov through raw -- which the runtime
    // treats as VERTICAL FOV, rendering ~112 deg horizontal for an 80 deg
    // setting (the "fov is different than the game" report).
    bool cameraFovFromFrustum;
    // Sample the camera in Tick right after the bone + rigid-attachment reads
    // and render with that sample, instead of reading it live when OnFrame
    // starts (after the resolve loop, several ms later -- time in which the
    // engine's overlapped update can advance the camera a frame past the
    // bones: animated geometry trailing the camera). ([Camera]
    // LatchWithBones, default 1; 0 = live read at OnFrame, as before.)
    bool cameraLatchWithBones;

    // [Output] (2026-09-27, world units / origin). Applied at the plugin's
    // output boundary only -- everything internal (extraction, culling,
    // lights' near-camera tests, bones) stays in FO4 units and world space.
    // All read once at startup (Restart in host settings): the scale is
    // baked into materials and retained registrations.
    //   ScaleEnabled / UnitScale: one uniform factor on every world-space
    //     quantity sent to Remix (instance + retained transforms, camera
    //     position and near/far, light positions and sizes, material
    //     distances, world-unit config values). Default factor 1.428571 =
    //     FO4 units -> centimetres (Remix's native unit; 70 units = 1 m).
    //     Light radiance is unchanged (sphere radius and distance scale
    //     together, so irradiance is preserved).
    //   SetSceneScale: with the scale on, push rtx.sceneScale = 0.7 x
    //     UnitScale (render units per cm; 1.0 at the default) so the
    //     runtime's metres (atmosphere/NuMOS, fog, volumetrics) match.
    //   ScaledConfigVars: "key=value,key=value" of rtx options in FO4 world
    //     units; pushed multiplied by UnitScale while the scale is on.
    //   Everything sent is relative to a camera-following render origin
    //     (output units, a multiple of 4096, re-homed when the camera is more
    //     than one grid step away). Retained registrations keep absolute
    //     (scaled) transforms and get the origin through
    //     DrawRetainedInstances; the runtime is told the origin
    //     (__mcrtx.world_origin.*, rtx.worldOrigin.enable) and re-expresses
    //     what it keeps when it moves.
    bool     outputScaleEnabled;
    float    outputUnitScale;
    bool     outputSetSceneScale;
    char     outputScaledConfigVars[1024];
    // [Output] MinNearPlane: raise the camera near plane sent to Remix to at
    // least this many FO4 units (wobble test, cf. rtx.nearPlaneOverride, which
    // the runtime forces off for API cameras). 0 = the game's near plane.
    float    outputMinNearPlane;       // default 0

    // [Overlay]
    // HUD/Scaleform overlay submission via Remix's DrawScreenOverlay API.
    // Requires a runtime built with the rtx_fork_overlay.cpp layout fix
    // (dxvk-remix 8990aed, 2026-07-02): older runtimes created the overlay
    // image with VK_IMAGE_LAYOUT_UNDEFINED and tripped
    // assert(dstLayout != VK_IMAGE_LAYOUT_UNDEFINED) in dxvk_barrier.cpp on
    // the first HUD upload. The code default stays OFF (a missing ini key on
    // an un-fixed runtime must not crash), but the shipped ini enables it as
    // of 2026-07-03. Known costs when enabled: the capture is
    // a CopyResource + blocking Map on the game's render thread each frame
    // the UI draws, and interactive-menu input focus is not routed (pixels
    // only -- fine for the passive HUD).
    bool hudOverlayEnabled;
    bool otherMenus;               // guest_menus.h

    // After Remix's overlay window registers raw input with RIDEV_NOLEGACY on
    // the keyboard, WM_KEYDOWN/WM_KEYUP stop being delivered to ANY window in
    // this process -- including the game window. When restoreLegacyInput is
    // true, the plugin issues a RIDEV_REMOVE for keyboard right after Remix's
    // Startup, restoring legacy keyboard messages to the game. Default false:
    // with the single-window output the game keeps its own raw-input
    // registration, and the RIDEV_REMOVE workaround breaks game keyboard input.
    bool restoreLegacyInput;

    // [Performance]
    // Share Remix mesh handles across drawables with byte-identical geometry
    // and material, and batch identical drawables in OnFrame via
    // remixapi_InstanceInfoGpuInstancingEXT. Saves BLAS/VRAM and per-frame
    // DrawInstance count. Default true; flip false to fall back to a
    // unique-mesh-per-drawable rendering path if a regression appears.
    bool gpuInstancingEnabled;
    bool skipMissingIniFiles;  // SkipMissingIniFiles (1): src/long_mod_lists.h
    int maxOpenFiles;          // MaxOpenFiles (8192), 0 = the game's own limit

    // Batched-draw mirrored-facing fix (2026-07-08). dxvk-remix decides its
    // facing-flip compensation for mirrored transforms from the draw call's
    // BASE transform only (RtInstance::m_isObjectToWorldMirrored,
    // rtx_instance_manager.cpp:1300) and composes GPU-instancing per-instance
    // transforms into the TLAS transform (rtx_accel_manager.cpp:1135), which
    // per the Vulkan spec cannot change facing. The batched path used to send
    // identity base + det<0 per-instance transforms (every FO4 placement is
    // mirrored by the Beth->Remix X/Y swap), so batched instances rendered
    // with facing OPPOSITE to single-member draws of the same data: repeated
    // single-sided statics (street lamps, PA stands, merge-expanded records,
    // the "unidentified exterior inverted culling") were inside-out. When
    // true, OnFrame hoists the X/Y-swap reflection P into the batched base
    // transform and pre-multiplies each member transform by P^-1 (row 0/1
    // swap); composed placement is unchanged, facing matches the single path.
    bool batchedMirrorBase;

    // [Precombines]
    // Expand each BSMergeInstancedTriShape into one Remix drawable per
    // hardware instance, with transforms read from the shape's structured
    // instance buffer (see lighting_static.cpp ReadMergeInstanceTransforms).
    // Without this, merged precombined geometry (Sanctuary roads, light
    // poles, hedges) renders once, unrotated, at the cluster origin.
    // Requires gpuInstancingEnabled (extras would otherwise each build a
    // full Remix mesh); silently inactive when that is off.
    bool mergeInstanceExpansion;

    // Rotation reading of the 80-byte instance records. true = the stored
    // rows are used as-is (engine row-vector convention); false =
    // transposed reading. Together with MergeInstanceConjugate this makes
    // every decode variant reachable from the ini without a rebuild while
    // the true record convention is pinned down empirically.
    bool mergeInstanceRowVector;

    // Interpret the instance records in the X/Y-swapped space (M' = P*S*P,
    // t' = P*t) before composing. Covers the hypothesis that the game
    // authors the GPU records in its render-mirrored coordinate order
    // rather than scene-graph order. Net linear map per (RowVector,
    // Conjugate), for an identity leaf: (1,0) P*S^T; (0,0) P*S;
    // (1,1) S^T*P; (0,1) S*P.
    bool mergeInstanceConjugate;

    // Partition multi-segment merged shapes by capturing the engine's own
    // DrawIndexedInstanced parameters for the shape's instance buffer
    // (draw_capture.h): per-sub-model index ranges + record counts, exactly
    // as vanilla renders them. Adds a DrawIndexedInstanced vtable hook
    // (one atomic load per draw once idle). Off = take-5 heuristics only
    // (equal-block split, else whole mesh x all records).
    bool mergeInstanceDrawCapture;

    // Render merge-expanded precombine geometry double-sided (default true,
    // the 2026-07-07 vanilla-faithful choice: baked kit content winding is
    // not consistently front-facing under our decode). Set false for the
    // single-sided experiment -- the inside-out evidence that forced
    // double-siding predated the batchedMirrorBase fix, which may have been
    // the real culprit; single-sided merges re-enable the per-instance
    // mirrored-record winding flip and would be a path-tracing perf win if
    // the content winding holds up.
    bool mergeTwoSided;

    // Let identical merge sub-meshes from DIFFERENT merged shapes share one
    // Remix mesh (and so one GPU-instanced bucket). 65cd7f9's compaction made
    // identical kit-piece blocks byte-identical across buildings; with this
    // off, sharing stays inside one merged shape, as it was before that
    // change. Placement-corruption suspect (2026-09-22 downtown Boston).
    bool mergeShareSubMeshes;

    // [Grass] (2026-09-23 missing-grass fix). Engine grass is drawn as
    // BSMultiStreamInstanceTriShape leaves (one per grass model per 12x12-
    // cell block): one grass model plus per-cell placement streams the
    // vertex shader applies. Two bugs hid it: the parser shifted the vertex
    // attribute offsets by the instance-stream stride (UVs read as 0,0), and
    // the resolver submitted the bare model once at the block origin. On:
    // parse the model correctly and submit one drawable carrying every
    // placement as a GPU-instance list; Tick rebuilds the list when cells
    // add or drop grass. Off = old behaviour.
    bool     grassInstances;           // [Grass] ExpandInstances (default true)
    // [Foliage] LeafLight: light through leaves, 1 = as much as the game's soft light, 0 = none. Default 1.
    float    leafLight;
    // Placements submitted per grass shape, nearest first. 0 = no cap.
    uint32_t grassMaxInstancesPerShape; // [Grass] MaxInstancesPerShape (default 4096)
    // Placements farther than this from the player (world units) are left
    // out; the list is rebuilt after the player walks a quarter of it.
    // 0 = no limit (every placement the engine generated).
    float    grassMaxDistance;          // [Grass] MaxDistance (default 8192)
    // Size of the world-space square cells a capped list is chosen in (world
    // units). When a shape has more placements in range than the cap, whole
    // cells are kept, nearest first, and a kept cell stays until another is a
    // full cell nearer, so walking changes only the cells at the edge.
    // 0 = the nearest placements one by one.
    float    grassTrimCellSize;         // [Grass] TrimCellSize (default 1024)
    // [Foliage] MeshOverrides (default false): replace alpha-tested grass /
    // plant cards with generated solid blade meshes from
    // Data\FO4Remix\MeshOverrides (mesh_override.h, tools/foliage_mesher).
    bool     foliageMeshOverrides;
    // [Foliage] wind (the research notes, section 7). Sent only
    // when the runtime reports remixapi_InstanceInfoWindEXT (API 1.15):
    // revision 1 for trees, 2 for grass; otherwise nothing changes.
    //   WindAnimation (default false since 2026-12-16: 256 trees cost ~10 fps): loose Tree_Anim trees and shrubs within
    //     WindRadius (world units, default 12600 = 180 m; the outer quarter
    //     fades out) sway with the game's wind, at most WindMaxTrees (default
    //     256) nearest first. The runtime moves their vertices on the GPU
    //     (rtx.windDeform.enable) and refits each one's BLAS. While on (and
    //     supported), loose tree shapes get private meshes and are drawn per
    //     frame. Precombined trees stay still.
    //   WindGrass (default false): engine grass leans with the wind, each
    //     placement as a whole (a shear of its transform, the runtime's
    //     rtx.windDeform.instanceShear). Grass with wind is drawn per frame.
    //   WindGrassAmplitude (default 1.0): scales the grass lean.
#define WIND_RADIUS_DEFAULT 12600.0f
#define WIND_MAX_TREES_DEFAULT 256u
    bool     windAnimation;
    float    windRadius;
    uint32_t windMaxTrees;
    bool     windGrass;
    float    windGrassAmplitude;
    // [Foliage] PlantLook (plant_look.h): the look of the plants in the
    // FO4RTX-Plants mod. 0 dead (default), 1 autumn, 2 summer, 3 winter.
    uint32_t plantLook;

    // [Replacements] Stable asset keys (asset_keys.h,
    // docs/modding-replacements.md). Each chains remixapi_AssetKeyEXT with a
    // key built from game data, so Remix mod replacements (mesh_<KEY>,
    // mat_<KEY>, light_<KEY>) match in every session.
    //   StableMeshKeys     -- meshes: model path + shape name + shape index,
    //                         else the content hash; the old handle is the
    //                         alias (default true).
    //   StableMaterialKeys -- materials: diffuse + normal + smoothness file
    //                         names (default true). The runtime then no longer
    //                         looks the material up by its content hash.
    //   StableLightKeys    -- lights: plugin file + local form ID, or the
    //                         light's place in its owner's 3D; the light hash
    //                         stays the alias and the fallback (default true).
    //   LogAssetKeys       -- log each new key once ([AssetKey]) (default false).
    bool     stableMeshKeys;
    bool     stableMaterialKeys;
    bool     stableLightKeys;
    bool     logAssetKeys;
    //   SplitPlacedShapes  -- find the shapes of replacement mods in baked
    //                         meshes whose vertices are already placed
    //                         (placed_shapes.h, default true).
    bool     splitPlacedShapes;

    // [Terrain] (2026-09-23 terrain-blend fix). Full-detail landscape
    // quadrants (BSLightingShaderMaterialLandscape) blend up to four texture
    // layers per pixel by per-vertex weights (landscape PS: albedo =
    // sum w_k * diffuse_k * vertex colour, same for normal and _s). A Remix
    // material has one texture set, so the quadrant used to render with its
    // first layer only. On: render the engine's blend into one albedo /
    // normal / smoothness texture per quadrant on the GPU (terrain_bake.h),
    // mapped with a planar UV over the quadrant, cached by content, baked
    // when the quadrant resolves (cell load).
    bool     terrainBlendLayers;       // [Terrain] BlendLayers (default true)
    // Baked texture edge per quadrant (a quadrant is 2048 world units).
    // Three RGBA8 images with mips: 512 = ~4 MiB, 1024 = ~16 MiB.
    uint32_t terrainBakeSize;          // [Terrain] BakeSize (default 512)
    // Quadrants whose centre is within BakeNearRadius of the player when
    // they resolve are baked at BakeSizeNear instead (0 = never).
    uint32_t terrainBakeSizeNear;      // [Terrain] BakeSizeNear (default 1024)
    float    terrainBakeNearRadius;    // [Terrain] BakeNearRadius (default 4096)
    // How BlendLayers renders the layers (2026-09-24, fo4/grass-omm-2).
    //  0 = Bake: the blend rendered into one texture set per quadrant (above).
    //      One 512/1024 image per 2048-unit quadrant cannot hold layers the
    //      engine tiles at their own texel density: blurry, stretched ground.
    //  1 = Layers: every triangle is drawn with its strongest layer's own
    //      textures at the engine's UV (opaque), and its second-strongest
    //      layer on top as a vertex-alpha decal (alpha = w2 / (w1 + w2)).
    //      Full texture resolution, native tiling, the engine texture paths
    //      (replaceable by their hashes). A third/fourth layer on the same
    //      triangle is dropped (its weight renormalised away).
    uint32_t terrainLayerMode;         // [Terrain] LayerMode (default 1)
    // Layers mode: an overlay triangle whose three corner alphas are all
    // below this is left out (its second layer is too faint to see).
    float    terrainLayerMinAlpha;     // [Terrain] LayerMinAlpha (default 0.02)

    // [Experimental] ElideRetainedStatics (default 1). Live. While the game's
    // raster is suppressed, the lighting capture hook returns an empty pass
    // list for full-detail statics of attached exterior cells that Remix
    // already holds as retained instances, so the engine accumulates and
    // issues no draws for them. What is sent to Remix is unchanged. Needs
    // FastSightings, the dirty-driven retained scene and [Culling]
    // LodEngineResidency + FullDetailFollowsCell.
    // [Elide] counters on the [Sightings] log line (semantic_capture.cpp).
    bool elideRetainedStatics;

    // Max concurrent async texture readbacks (staging textures in flight).
    // Directly sets scene pop-in time after a load: a slot turns over in
    // ~2-3 ticks, so N slots resolve ~N textures per few frames. Staging
    // VRAM is transient (~1.4MB per 1K BC7 chain). 0 = built-in default.
    uint32_t maxPendingTextureReadbacks;

    // Percentage of logical CPU cores given to the async texture-decode
    // worker pool (BC decompression + per-pixel transforms off the game
    // render thread; see bs_extraction.cpp). Workers run at below-normal
    // priority, so this sets decode throughput -- i.e. how fast textures
    // finish during streaming -- without contending with the game's own
    // threads when the CPU saturates. Resolved worker count is
    // round(cores * percent / 100), clamped to [1, cores - 1]; the pool
    // must never be empty (queued textures would never finish and nothing
    // would render). Default 25 (%): 2 workers on 8 cores, 4 on 16, 8 on 32.
    uint32_t decodeWorkerPercent;

    // Absolute ceiling on the decode pool regardless of the percentage
    // (0 = no cap). BC decode is memory-bandwidth-bound, not compute-bound:
    // on a 32-logical-core machine the 25% default resolved to 8 workers and
    // measured SLOWER than 4 (2026-07-09 user report) -- past ~4 threads the
    // decoders fight each other and the game for DRAM instead of adding
    // throughput. Default 4.
    uint32_t decodeWorkerMax;

    // Off-thread the mesh resolve parse and the merge-chunk bake
    // ([Performance] AsyncMeshParse, default 1). The resolver snapshots the
    // engine-side VB/IB bytes on the game thread (bounded memcpy) and runs
    // the per-vertex decode / chunk-bake build pass on a 2-thread mesh
    // worker pool -- these were the last big always-on game-thread costs of
    // a resolve (35ms single-item [ResolveBudget] hitches on giant
    // precombine merges). 0 = legacy inline parse (safety fallback; costs
    // the full decode on the game render thread again).
    bool asyncMeshParse;

    // Create static meshes with the Remix API v-next mesh path
    // ([Performance] VNextMeshes, default 1) when the runtime has it (API 1.2+
    // with the needed formats): the engine's own vertex records and 16-bit
    // indices go to CreateBufferFromData + CreateMeshFromBuffers and the
    // runtime decodes them on the GPU, instead of the 64-byte
    // remixapi_HardcodedVertex arrays through CreateMeshBatched. Mesh hashes
    // do not change. 0 = always the CreateMesh path. Applies to meshes created
    // after a change. See the research notes.
    bool vnextMeshes;

    // Hand textures that take the CPU path to the runtime as the engine
    // stores them ([Performance] VNextTextures, default 1) when the runtime
    // has it (API 1.6+, remixapi_TextureInfoHostImportEXT): BC1 cutouts, BC2
    // and BC4 keep their blocks, and smoothness and normal maps keep theirs
    // with the runtime decoding the encoding, instead of being decoded to
    // RGBA8 on the decode workers. Texture hashes do not change. Tints,
    // palettes, luminance alpha and the metal floor keep the CPU path. 0 =
    // the old decode. Applies to textures extracted after a change. See
    // the research notes.
    bool vnextTextures;

    // SOFT byte budget (MiB) for the CPU-side decoded-texture cache in
    // bs_extraction (the name+resolution-keyed mip-chain cache that feeds
    // SubmitDrawable re-supplies). Decoded RGBA chains are large (~22 MiB
    // per 2048^2) and the cache previously grew without bound for the whole
    // session (multi-hour play = unbounded RAM). Past the budget, entries
    // untouched for kTexCacheColdFrames are evicted oldest-first; HOT
    // entries are never evicted even over budget -- this cache is the live
    // working set, and evicting hot entries triggers a re-readback/
    // re-decode feedback loop (the 2026-07-10 crash-in-5-seconds
    // deployment). 0 = unbounded (legacy).
    uint32_t cpuTextureCacheMiB;

    // Longest texture edge this plugin will extract and upload to Remix
    // ([Materials] MaxTextureDimension, default 2048, 0 = uncapped). Larger
    // resident textures upload from the first mip at or under the cap --
    // the engine's own chain provides it, no resampling. Exists for texture
    // mods: 4K packs resident at load put ~4x the bytes in the Remix
    // material-texture pool (11.4 GiB observed, paging the process out of
    // the adapter budget), plus 4x the readback/decode/CPU-cache cost.
    // Vanilla content tops out at 2048, so the default only affects mods.
    // Applied consistently to the resolution hash fold, the readback, and
    // the upgrade-poll compare (see CapDim in bs_extraction.cpp).
    uint32_t maxTextureDimension;

    // Persistent disk cache of CONVERTED texture chains ([Materials]
    // DiskTextureCache, default 1). The convert stage (BC decode +
    // octahedral/invert/tint/palette bakes) costs ~11ms per chain across
    // ~2k unique chains in a fresh area -- the pop-in floor once the rest
    // of the pipeline went async. The output is deterministic per content
    // hash, so it is written once to %LOCALAPPDATA%\FO4Remix\texcache and
    // later sessions stream the converted bytes from disk instead. The key
    // holds the file the texture came from (texture_stamp.h): another
    // texture mod is converted anew.
    bool     diskTextureCache;
    // Folder size cap in GiB ([Materials] DiskTextureCacheGiB, default 8).
    // Checked once per session on a worker thread; oldest files (by last
    // write) are deleted until the folder is back under 90% of the cap.
    uint32_t diskTextureCacheGiB;

    // Also swallow the engine's FINAL COMPOSITE onto the swapchain
    // backbuffer ([Performance] SuppressBackbufferComposite, default 1).
    // Only meaningful with SuppressGameRaster=1, whose UI phase forwards
    // everything after the first UI-RT bind -- including the composite.
    // That composite existed to keep the game window's own UI live, and
    // since the Remix output became a child window covering the entire
    // client area nobody sees it: the HUD overlay takes its pixels from
    // the UI render target directly. Set to 0 if save thumbnails matter --
    // the engine reads those back off the backbuffer.
    bool suppressBackbufferComposite;

    // Register static draws with the runtime once and replay them with one
    // call per frame, instead of one DrawInstance per bucket per frame
    // ([Performance] RetainedInstances, default 1). Only the changes --
    // new buckets, moved placements, culled/uncovered buckets -- cross the
    // API each frame, in one batched call. Skinned and first-person draws
    // change every frame and stay on DrawInstance. Needs a runtime that
    // exports the retained-instance entry points; 0 restores the old path.
    bool retainedInstances;
    // Skinned draws are registered too; their bones go out again only when
    // the game moved them (most of Skyrim's trees are skinned and stand
    // still). Off by default.
    bool retainSkinned;

    // Drive OnFrame's static scene from change marks instead of rebuilding
    // every bucket every frame ([Performance] DirtyDrivenScene, default 1;
    // review finding F5). Static buckets are filed as drawables come and go
    // and re-emitted only when their membership, a member's pose or a
    // record input changes; skinned, first-person and LOD-chunk buckets
    // keep the full per-frame pass. Active only with RetainedInstances and
    // [Culling] KeepRetainedWhenCulled (with both, static buckets are never
    // culled, so their draws cannot change otherwise). 0 = full per-frame
    // rebuild as before.
    bool dirtyDrivenScene;
    // Every this many frames the dirty-driven scene checks itself: the
    // bucket membership against the drawable map, and every clean static
    // bucket re-emitted as a probe (a probe that changes anything in the
    // runtime is a missed change mark). Mismatches are logged as
    // "[Scene] verify MISMATCH" and repaired. Costs one full-rebuild frame
    // per period ([Performance] DirtySceneVerifyFrames, default 1800;
    // 0 = off).
    uint32_t dirtySceneVerifyFrames;
    // Frame pacing (2026-09-23): the verify probe above re-emitted every
    // clean static bucket (~8000 in Sanctuary) in ONE frame -- a 12-25 ms
    // hkPresent burst every 1800 frames plus the matching retained
    // re-registration burst on the runtime's CS thread. The probe is now
    // spread over this many consecutive frames (each frame probes the
    // buckets whose key hash falls in its slice); the membership check
    // still runs once, on the first slice. 1 = the old single-frame pass.
    // ([Performance] DirtySceneVerifySlices, default 30.)
    uint32_t dirtySceneVerifySlices;
    // Dirty-driven scene: a retained registration whose bucket lost its last
    // member (the engine destroyed the geometry, a cell unloaded) is hidden
    // the same frame and destroyed within this many frames, in one batch
    // with every other one that died in the window, and always before its
    // mesh handle. A bucket that comes back before the batch is shown again.
    // 0 = hidden and destroyed after the 300-frame idle window
    // ([Performance] RetainedDestroyBatchFrames, default 30).
    uint32_t retainedDestroyBatchFrames;
    // A live pose is applied (and sent to the runtime) only when a
    // translation component moved more than this many game units or a
    // rotation/scale component more than a thousandth of it, measured from
    // the pose last applied. Keeps ulp-level engine noise on objects at
    // rest from reading as a move (the runtime compares transforms
    // bitwise). 0 = bitwise. ([Performance] PoseDeadband, default 0.01.)
    float    poseDeadband;
    // Reuse finished texture-readback staging textures of the same shape
    // instead of creating one per readback (a driver allocation on the
    // render thread). Budget in MiB for parked ones; 0 = off.
    // ([Performance] ReadbackStagingPoolMiB, default 64.)
    uint32_t readbackStagingPoolMiB;
    // Map a HUD/UI readback staging slot only after an event query ended
    // behind its copy has signaled (CPU overlay fallback). Under DXVK a Map
    // on an unfinished copy synchronizes with the CS thread even with
    // DO_NOT_WAIT. ([Performance] FenceOverlayReadback, default 1.)
    bool     fenceOverlayReadback;
    // Respond to the runtime's VRAM budget (remixapi_GetMemoryPressure):
    // when the runtime has spent its own levers and asks the host to release
    // content, the sweep parks submitted drawables beyond
    // MemoryPressureMinDistance, furthest first, MemoryPressureBatch per
    // sweep (every 60 frames), by distance only. They come back once the
    // runtime reports no pressure, or when the player is within 90% of the
    // distance. No effect with a runtime that lacks the export.
    // ([Performance] RespondToMemoryPressure, default 1;
    // MemoryPressureMinDistance, default 12288 units = 3 cells;
    // MemoryPressureBatch, default 128.)
    bool     respondToMemoryPressure;
    float    memoryPressureMinDistance;
    uint32_t memoryPressureBatch;

    // Resolve-loop VRAM gate ([Performance] ResolveVramGatePct, default 100;
    // 0 = off): new drawables are not resolved while the driver's process
    // usage minus DXVK's free space inside its allocator chunks is above
    // this percent of the driver budget. (Until 2026-09-26 it compared
    // DXVK's allocated bytes, which never shrink, and latched off for the
    // rest of the session -- see Tick in semantic_capture.cpp.)
    uint32_t resolveVramGatePct;

    // With retained instances, keep frustum/occlusion-culled static buckets
    // registered and visible instead of hiding them ([Culling]
    // KeepRetainedWhenCulled, default 1). A hidden draw ages out of the
    // runtime after a few frames and is rebuilt on the next look back --
    // the VRAM/acceleration-structure churn seen when turning around -- and
    // off-screen geometry also belongs in reflections and GI. Culling still
    // applies to per-frame (skinned, first-person) draws.
    bool cullingKeepRetained;

    // Run the save-load reset (drop tracked drawables, captures and Remix
    // handles, gate resolves) when the loading screen opens for a load door
    // or fast travel, not only for save loads ([Performance]
    // ResetOnLoadingMenu, default 1). Otherwise the previous cells' statics
    // keep drawing at their old coordinates until the TTL evicts them.
    bool resetOnLoadingMenu;

    // Multiply albedo by the mesh's vertex colours (AO/dirt paint, tints),
    // as FO4's shader does when the geometry carries a colour stream
    // ([Materials] VertexColors, default 1). Sent as colour arg 2 =
    // VertexColor0 on the instance blend ext; meshes whose colours are not
    // applied carry white. 0 restores the old flat look.
    bool vertexColorsEnabled;

    // Import emissive, normal and smoothness maps straight from the game's
    // GPU textures, as diffuse maps already are ([Performance]
    // GpuImportMaterialMaps, default 1). The runtime decodes the normal and
    // smoothness encodings in its shader instead of the plugin reading the
    // textures back and converting them. 0 keeps those maps on the CPU path.
    bool gpuImportMaterialMaps;

    // Hand the UI render targets to the runtime on the GPU
    // (remixapi_DrawScreenOverlayD3D11) instead of reading them back through
    // the staging ring and un-premultiplying on the CPU ([Performance]
    // GpuHudOverlay, default 1). Falls back to the CPU path when the runtime
    // lacks the export or refuses it (rtx.enableGpuScreenOverlay off).
    bool gpuHudOverlay;

    // Suppress the game's own raster draws at the D3D11 hook layer
    // (raster_suppress.h has the full design). The engine keeps running its
    // complete CPU render loop -- GetRenderPasses detours, DrawCapture
    // chunk observation, texture streaming, and readbacks all still work --
    // but scene draw calls are not forwarded to the driver: game-side
    // textures become WDDM-demotable instead of pinning VRAM against the
    // path tracer (the modded-texture budget fight), and the raster GPU
    // cost disappears. Still executed: the frame's UI PHASE (first UI-RT
    // bind through end of frame -- Scaleform glyph atlases, filters, and
    // the backbuffer composite live in intermediate targets, so the whole
    // tail forwards; scene/shadow/post passes run before it and stay
    // suppressed) and draws inside occlusion-query scopes. Wants
    // [Overlay] HudOverlayEnabled=1. The game window shows live UI over a
    // stale scene while this is on. Default 1 (2026-09-22: on the native
    // D3D11 path the Remix output replaces the frame, so the raster was
    // pure GPU cost), which is why HudOverlayEnabled also defaults to 1.
    bool suppressGameRaster;

    // After a save/door load reset or a stale unlock, accept a sole-bind of
    // the PREVIOUS interface RT (kept referenced, so the pointer cannot be
    // recycled) as re-detection, without waiting for the engine to clear it
    // ([Performance] UiRelockOnPreviousRT, default 1). In gameplay the
    // engine rarely clears that RT, so clear-based detection could not
    // re-lock: run 35 ran the game's full raster frame under the path tracer
    // for ~7 minutes after a door load, until a pause menu cleared it.
    bool uiRelockOnPreviousRT;

    // Raster gate latch ([Performance] RasterGateLatch, default 1, bug fix
    // 2026-09-28). Once a valid Remix frame is produced inside the world, the
    // Remix output (and raster suppression) stays on until positive evidence
    // says the game frame is wanted: loading screen / main menu (LoadingMenu
    // watch), no player camera, or a failed Remix submit. Frames without a
    // scene mesh (VATS, resolve gate, load resets) are rendered by Remix
    // instead of handing the screen back to the game raster. 0 = old per-frame
    // scene-ready decision. Every flip logs [RasterGate]. See window_manager.h.
    bool rasterGateLatch;

    // Keep the interface-RT lock while the UI is hidden ([Performance]
    // UiKeepLockWhileHidden, default 1, bug fix 2026-09-26). Console `tm`
    // stops every UI draw; after 300 quiet presents the stale-lock unlock
    // dropped the interface RT, and when the HUD came back it was never
    // cleared by the engine, so nothing re-detected it and no HUD was
    // captured until a pause menu cleared the RT (run 35: [UIHidden] at
    // 4643, unlock at 4925, re-detect only at 23695). While the overlay is
    // in its hidden-clear state (no UI layer drawn or bound at all) the
    // quiet time is the hidden UI, not a switched RT, so it no longer counts.
    // Loads still reset the lock through the load reset.
    bool uiKeepLockWhileHidden;

    // With SuppressGameRaster, also skip the game's compute dispatches
    // outside the UI phase and occlusion scopes ([Performance]
    // SuppressGameCompute, default 1): lighting, AO, god rays and post run
    // as compute and were still executing under the path tracer.
    bool suppressGameCompute;

    // Fail-safe raster suppression ([Performance] RasterSuppressFailSafe,
    // default 1, 2026-10-11). While the raster gate holds the Remix output,
    // the game's scene is suppressed whether or not the UI render target is
    // known; UI draws are recognised by signals that need no detection (the
    // Scaleform HAL scene scope, a UI-target fingerprint bind), a missing
    // Remix frame clears the backbuffer instead of presenting the suppressed
    // game frame, and a scene leak self-heals. 0 = the old behaviour:
    // suppression dormant until the UI RT is detected, leaks only logged.
    bool rasterSuppressFailSafe;

    // Per-Tick wall-clock budget (milliseconds) for the semantic-capture
    // resolve loop (2026-07-09 hitching fix). Tick runs on the game render
    // thread inside hkPresent; a cell attach makes hundreds of drawables
    // resolvable in the same tick, and each resolve pays mesh parse + CPU
    // BC-decompress of every texture mip + Remix handle creation -- measured
    // 12.6ms AVERAGE per game frame during streaming windows (spikes far
    // higher), the "hitching when new geometry loads" report. The loop now
    // stops after this many ms and picks the backlog up next tick (entries
    // stay due; the work self-drains). At least one resolve always runs per
    // tick so a single over-budget item can't stall progress. 0 = unbounded
    // (legacy burst behavior).
    float resolveBudgetMs;

    // [Performance] ResolveSlowLogMs (default 5, 0 = off). Any single
    // resolve attempt or upgrade poll that holds the game thread longer
    // than this logs one [ResolveSlow] line: the drawable, its diffuse
    // texture, and the time spent in each step. Rate-limited.
    float resolveSlowLogMs;

    // [Performance] MaxUploadMiBPerTick (default 48, 0 = uncapped). Hard cap
    // on bytes handed to the runtime per tick (CreateTexture chains +
    // CreateMesh geometry). Every byte becomes CS-chunk payload; the
    // 2026-07-17 hang dump proved the failure mode when a burst outruns the
    // CS thread's drain rate: CS-queue backpressure blocks the present
    // thread inside FlushCsChunk while it holds the device spinlock, and
    // the game thread spins unboundedly entering its next create call. The
    // supply-pass zero-copy (5b5b956) removed the memcpys that had been
    // accidentally rate-limiting exactly this.
    uint32_t maxUploadMiBPerTick;

    // Frame pacing (2026-09-23): wall-clock budget (ms) for applying the
    // game thread's queued scene ops (handle creates, texture replaces,
    // releases) at the top of RemixRenderer::OnFrame. The byte cap above
    // does not bound time: run8 showed five consecutive frames spending
    // 22-32 ms there (onFrame.pre) on texture-upgrade traffic that stayed
    // under 48 MiB, each frame 10-18 ms over the median. Ops past the
    // budget stay queued, in order, for the next frame; at least one op
    // always runs. 0 = no time budget. ([Performance] SceneOpsBudgetMs,
    // default 4.)
    float    sceneOpsBudgetMs;

    // Frame pacing (2026-09-23): end the texture-readback event query right
    // after the game's Present instead of at the end of the resolve loop.
    // Under DXVK an event-query End() flushes the D3D11 context
    // (FlushImplicit with a strong hint), and mid-frame that flush blocks on
    // the CS-thread back-pressure: run8 logged 19-25 ms game-thread stalls
    // in tick.resolve with <1 ms of actual resolve work. Right after Present
    // the context was just flushed, so the End rides the next flush for
    // free. Tickets become mappable one frame later.
    // ([Performance] ReadbackFenceAfterPresent, default 1.)
    bool     readbackFenceAfterPresent;

    // Plugin CPU pass (2026-09-23, the research notes). Each is a
    // pure cost cut with the same output as the path it replaces; 0 restores
    // the old path for A/B. All live.
    //   IncrementalResolveScan -- the resolve loop's due-key scan visits only
    //       entries that can have work this tick (unsubmitted, cell anchor
    //       pending, a face, segment rebuild, live texture, Pip-Boy
    //       screen) plus the two 1/128 poll slots due this tick, instead of
    //       every tracked drawable.
    //   LodFastWalk ([Culling]) -- the per-tick LOD residency refresh walks a
    //       cached chunk list, shares each ancestor node's chain read across
    //       every chunk under it, reuses those reads for the parent-link test,
    //       prefetches the next chunks and copies segment records in one
    //       guarded read.
    //   FastLodSnapshots -- OnFrame's LOD age / engine-hidden snapshots come
    //       from one locked pass over the cached chunk list.
    //   RetainedIncrementalBookkeeping -- the per-frame retained bookkeeping
    //       visits only registrations not held by a clean static bucket.
    //   LruStampFrames -- a drawn member re-stamps its material and textures
    //       for the LRU at most every N frames (the LRU grace is 75-600
    //       frames). 1 = every frame.
    //   RenderCaptureUnlocked ([Skinning]) -- the render-time bone snapshot
    //       copies bones outside the skinned registry lock.
    bool     incrementalResolveScan;
    bool     cullingLodFastWalk;
    bool     fastLodSnapshots;
    bool     retainedIncrementalBookkeeping;
    uint32_t lruStampFrames;
    bool     skinnedRenderCaptureUnlocked;

    // [Window]. The Remix output surface is a WS_CHILD of the game window
    // filling its client area -- one window, always (window_manager.h has
    // the design). The old OverlayMode key, which chose between a topmost
    // click-through popup and a free-floating second window, is retired:
    // both were second top-level windows.
    //
    // Virtual-key code that toggles the Remix dev menu via SetUIState
    // (0 = disabled). Polled with GetAsyncKeyState on the Remix thread, so
    // it works regardless of which window has focus -- this makes the menu
    // reachable even with [Overlay] RestoreLegacyInput=1, whose documented
    // trade-off was losing the runtime's own raw-input hotkeys (Alt+X).
    // Default 0x77 (VK_F8).
    uint32_t windowMenuHotkey;

    // Virtual-key code that switches between the Remix output and the game's
    // own raster frame ([Window] RasterToggleHotkey, 0 = disabled; default
    // 0x79, VK_F10). Polled like MenuHotkey. Native D3D11 output only; see
    // "Raster view" in window_manager.h. Read once at startup.
    uint32_t windowRasterToggleHotkey;

    // [GameSide] engine-side render-pass skips (game_side_patches.cpp).
    // Each applies only while scene suppression is live (SuppressGameRaster
    // on, Remix output visible, UI RT known). The three skips default to 1;
    // the path tracer never uses the game's shadow maps or god rays. Live.
    //   SkipSunShadows   -- the per-frame "shadows enabled" flag is passed
    //                       as 0, so the engine takes its own no-sun-shadow
    //                       path: no cascade fitting, caster culls, cascade
    //                       or focus-shadow renders, god-ray volume or
    //                       shadow visibility query. Where that hook is
    //                       unavailable, the sun's Setup is skipped once its
    //                       cascades exist, which only freezes the cascades.
    //   SkipLocalShadows -- the Setup of shadow-casting point (parabolic)
    //                       and spot (frustum) lights returns false to the
    //                       two callers that honor it: no fitting, caster
    //                       cull, accumulation or map draws for them.
    //   SkipGodraysApply -- skip the NV god-ray composite into the HDR
    //                       target (discarded under suppression).
    bool gameSideSkipSunShadows;
    bool gameSideSkipLocalShadows;
    bool gameSideSkipGodraysApply;
    //   SkipRainRoofMap -- in rain the game finds out where roofs stop its own raindrops: a second
    //     visibility query (the game thread waits for it), a second cull and a depth picture, every
    //     frame. Only its raster rain reads the result. At least 0.3 ms per frame of the game
    //     thread. Default true.
    bool gameSideSkipRainRoofMap;
    //   SkipDecalPass -- the game sorts its projected decals (puddles, stains) and draws a box for each into the
    //     raster picture that Remix replaces. Default true.
    //   SkipAmbientOcclusion -- the game's own corner shading, for the same picture. Default true.
    bool gameSideSkipDecalPass;
    bool gameSideSkipAmbientOcclusion;
    //   FastVisibleLookup -- for every visible object of a plugin the game tries all plugin numbers up
    //     to the highest in use (one object of any light plugin: 254) with a table lookup each. Numbers
    //     no object has are answered at once. Same result. Default true.
    bool gameSideFastVisibleLookup;
    //   GuardTextureArrayUploads -- check each texture-array slice upload
    //                       against the array's format and size: pin the
    //                       array while it uploads, expand a BC1 slice in a
    //                       BC2/BC3 array, skip any other short slice.
    //                       Default 1. Not gated by scene suppression.
    bool gameSideGuardTextureArrayUploads;

    // [GameSideOverrides] in-memory game setting overrides
    // (game_setting_overrides.cpp). Each writes a game value while scene
    // suppression is live and restores it when suppression ends; Setting
    // overrides are also restored while the pause or main menu is open, and
    // every write of the game's INI files sees the restored value. Nothing
    // is written to disk. All default 0 until measured. Live.
    //   NoFocusShadows           -- the renderer's focus-shadow limits
    //                               (copies of iMaxFocusShadows and
    //                               iMaxFocusShadowsDialogue) = 0: no
    //                               per-actor focus-shadow selection.
    //   NoWaterDisplacements     -- bUseWaterDisplacements:Water = 0: no
    //                               ripple simulation or its render pass.
    //   NoDepthOfField           -- bDoDepthOfField:Imagespace = 0.
    //   NoRadialBlur             -- bDoRadialBlur:Imagespace = 0.
    //   NoPrecipitationOcclusion -- bPrecipitationOcclusion:Display = 0: no
    //                               top-down occlusion render for rain and
    //                               snow (takes effect at the next sky update).
    bool gsoNoFocusShadows;
    bool gsoNoWaterDisplacements;
    bool gsoNoDepthOfField;
    bool gsoNoRadialBlur;
    bool gsoNoPrecipitationOcclusion;
    //   MeshLodDistanceScale     -- the game's mesh-LOD switch distances x this
    //                               (mesh_lod_distance.cpp): objects keep full
    //                               detail farther out and change detail less
    //                               often, so fewer merged BLAS rebuilds. 1 =
    //                               the game's distances; capped at 20.
    //                               Default 4. Live.
    float gsoMeshLodDistanceScale;

    // [AddressCheck] startup check of every game address (game_addresses.h).
    //   VerifyBytes -- compare the bytes at each hook/call site and each
    //                  vtable's RTTI name with the table for the running
    //                  game version before anything is hooked; a mismatch
    //                  disables that entry's feature (Core: the plugin).
    //                  0 = trust the table (and any signature match) and
    //                  skip the comparisons (the old per-hook prologue checks
    //                  go with them). Read once at startup. Default 1.
    bool addrCheckVerifyBytes;

    // [Water] (the research notes). Resolve-time unless noted.
    //   WorldSpaceUVs    -- replace the water mesh's texcoords with world-XY
    //                       planar UVs, the mapping the game's water shader
    //                       uses for its normal layers. Mesh UVs gave a
    //                       stretched/degenerate normal map (and a broken
    //                       tangent frame) on cell water planes.
    //   UvTileSize       -- world units per primary normal-map tile; 0 = take
    //                       it from the water form (layer 1 UV scale).
    //   SyncAnimation    -- Live: drive the runtime's two animated-water
    //                       normal samples (velocities, secondary UV scale)
    //                       from the water form's layer 1/2 scroll + scale.
    //   AnimationSpeed   -- Live: multiplier on those velocities.
    //   LodWaterResidency -- tag water under the worldspace LOD tree as an
    //                       LOD chunk so the chunk filters hide it where the
    //                       loaded cells draw their own water (coplanar
    //                       duplicate = z-fight flashing).
    bool  waterWorldUVs;
    float waterUvTileSize;
    bool  waterSyncAnimation;
    float waterAnimationSpeed;
    bool  waterLodResidency;
    //   SkipDisplacementQuads -- do not submit wading/displacement water
    //                       (property flag 0x1): per-actor ripple-sim quads,
    //                       not a visible surface; coplanar with the water.
    bool  waterSkipDisplacement;
    //   CalmWaves         -- Resolve: the plugin's own fine waves instead of
    //                       the game's wave pictures. See wave_field.h.
    //   WaveStrength      -- Resolve: multiplier on the slope of those waves.
    bool  waterCalmWaves;
    float waterWaveStrength;
    //   Clarity           -- Resolve: how far light travels in water, as a
    //                       multiple of the water type's own fog depth
    //                       (kWaterParams.w, the game's depth at which its
    //                       fog fully covers the bed). See water_medium.h.
    float waterClarity;
    //   UnderwaterMedium  -- Live: while the camera is below the water
    //                       surface (engine TESWaterSystem flag + height,
    //                       with hysteresis), set a translucent absorbing
    //                       medium as the Remix camera medium
    //                       (remixapi_SetCameraMediumMaterial); cleared above
    //                       water. Also drives rtx.underwater.* when the
    //                       runtime has it. Default off until A/B'd.
    //   UnderwaterColorR/G/B -- Live: the medium's transmittance colour
    //                       (what is left of white light after Distance).
    //   UnderwaterDistance -- Live: its measurement distance, game units
    //                       (~70 per metre; default 105 = 1.5 m).
    bool  waterUnderwaterMedium;
    float waterUnderwaterColor[3];
    float waterUnderwaterDistance;

    // [Weather] (the research notes). Live. Reports the game's weather to
    // the runtime's weather presets: the current and outgoing weather as
    // "FormID, EditorID, class" (rtx.weather.gameWeather / gameWeatherOutgoing)
    // and the game's own transition (rtx.weather.gameWeatherBlend). The looks
    // are the runtime's preset files (rtx-remix/weather/*.conf).
    bool  weatherEnabled;           // Enabled, default false
    bool  weatherLog;               // log weather changes
    // RuntimePrecipitation: the runtime's raster particles draw rain and snow
    // (weather.rain / weather.snow in the presets). The game's falling rain
    // sheets are not submitted, and the precipitation game values
    // (__precip.scale, __precip.wind) are pushed. Ripples and splashes stay.
    bool  weatherRuntimePrecipitation;
    // WetSurfaces: the game's own world wetness drives the runtime's wet
    // surfaces (rtx.wetness.*). Default false until it has been judged in the
    // game (deploy/plans/wetness-20261227.md).
    bool  weatherWetSurfaces;
    // MoonThroughClouds: keep the moon (light and disk) while the game fades
    // it out under rain or overcast; Remix's clouds dim it. Default true.
    bool  weatherMoonThroughClouds;
    // MoonPhases: the moon follows the game's phase, and its light with it
    // (a new moon gives almost none, where the game's nights stay the same).
    // Off = always a full moon, so every night is equally bright. Default false.
    bool  weatherMoonPhases;
    // PrecipitationWind: wind speed in metres per second at the weather's
    // full wind speed, along the weather's wind direction (DATA byte 17).
    float weatherPrecipitationWind;

    // [GameSky] Live. Reports the Sky's live, blended fog and sunlight to the
    // runtime as NUMOS settings (the __sky.settings game value), applied over the
    // weather presets while rtx.weather.gameSky is on (the research notes,
    // "Live game sky").
    bool  gameSkyEnabled;           // Enabled, default true
    bool  gameSkyFog;               // fog visibility and clear zone from the fog distances
    bool  gameSkyFogColor;          // fog tint from the fog colour
    bool  gameSkySunlight;          // sunlight colour and strength
    // SunlightGameCurve: the sunlight to the power 2.2, as the game lights with
    // it. Overcast days get about 2.7 times less direct sun, evenings a redder
    // one. Default false: the exposure was tuned without it.
    bool  gameSkySunlightGameCurve;
    bool  gameSkySunGroundColor;    // Sunlight as NUMOS sunGroundColor (needs NUMOS 34c11e9), else a factor on sunIlluminance
    bool  gameSkyClosedInteriors;   // no sun, moon or sky light in interiors the game shows no sky in
    bool  gameSkyExposure;          // exposure bias from the game's light level (__sky.exposureBias)
    float gameSkyExposureStrength;  // stops of bias per stop of the game's light below a clear noon
    float gameSkyTwilightExposure;  // x the twilight exposure lift (bright dusk and dawn as in the game), 0 = off
    float gameSkyInteriorExposure;  // exposure bias in interiors, in stops
    float gameSkyInteriorNightDimming; // share of the runtime's night dimming that applies in interiors, 0..1
    float gameSkyUnitsPerMeter;     // game units per NUMOS haze meter (unitsPerMeter x hazeWorldScale)
    float gameSkyMaxVisibilityMeters; // MaxVisibilityMeters (3000): the clearest the air gets, 0 = no limit
    float gameSkyMaxClearZoneMeters;  // MaxClearZoneMeters (5): the most haze-free air around the camera, -1 = the game's
    float gameSkyFogHeightMeters;   // FogHeightMeters (15): NUMOS fog height falloff sent with the fog, 0 = the presets'
    // SunSource: where the Remix sun's direction comes from. 2 (default) = the
    // game's sun object by day (Sky +0x80), the modelled path at night, with a
    // smooth handover; 1 = the modelled path day and night; 0 = the plugin
    // before 2026-12-07 (modelled path, compass in the game's axes: the sun and
    // moon mirrored about the north-east line), for A/B. 2 needs [GameSky]
    // Enabled; with Enabled=0 it acts as 1 (the axes stay corrected).
    int   gameSkySunSource;
    float gameSkySunRotationOffset; // degrees, clockwise seen from above, on the sun and moon (testing; default 0)
    char  gameSkyPresetKeysToBase[256];  // comma list: preset keys the game's fog replaces (sent as key=base)
    // [Weather] MoonlightColor (src/scene_grade.h): how much of the game's night light colour the
    // sky's moon takes, 0..2 (0 = the real moon's colour, 1 = the game's, above 1 bluer still). Live. Default 1.6.
    float weatherMoonlightColor;

    // [SessionReport] the tester reporting kit (src/report/session_report.h).
    // Read once at startup.
    //   Archive        -- zip each session into rtx-remix\logs\archive.
    //   Reporter       -- start FO4RTX-Reporter.exe, which zips the session
    //                     however the game ends (needs Archive).
    //   ArchiveKeep    -- the newest zips kept.
    //   ScrubUserName  -- replace the Windows user name in the zip's copies.
    //   Snapshots      -- loadorder.txt, loadorder-changes.txt and config\.
    //   HangSeconds    -- a small dump after this long without a frame while
    //                     the game is in front and not loading (0 = off).
    //   MarkKey        -- "[Mark] #N" plus a screenshot ("F11", a letter or
    //                     digit, or a virtual-key code; empty or 0 = off).
    //   CrashLog       -- rtx-remix\logs\crash-<time>.txt on a crash.
    //   DebugCrashKey / DebugHangKey -- test keys that crash the game or block
    //                     its main thread on purpose (empty = off).
    bool     sessionArchive;
    bool     sessionReporter;
    int      sessionArchiveKeep;
    bool     sessionScrubUserName;
    bool     sessionSnapshots;
    uint32_t sessionHangSeconds;
    char     sessionMarkKey[16];
    bool     sessionCrashLog;
    char     sessionDebugCrashKey[16];
    char     sessionDebugHangKey[16];
};

// Global config instance
extern PluginConfig g_config;

// [Output] ScaleEnabled / UnitScale: Remix units per FO4 unit at the output
// boundary (1 when the scale is off). Session-constant (read at startup).
inline float OutputUnitScale() {
    return g_config.outputScaleEnabled ? g_config.outputUnitScale : 1.0f;
}

// Load config from FO4RemixPlugin.ini next to the DLL.
// Call once at plugin load time.
void LoadConfig();

// Load config from the given ini file. A missing file or key reads as the
// code default. LoadConfig calls it with the ini next to the DLL.
void LoadConfigFrom(const char* iniPath);

// The ini path LoadConfig read (empty if the DLL path was unresolvable).
const char* GetPluginIniPath();

// Code defaults of the [Weather*] preset table (before ini overrides).
