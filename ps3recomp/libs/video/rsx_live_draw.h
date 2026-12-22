/*
 * ps3recomp - Track B live NV4097 draw path (LAYER 2 -> live backend)
 *
 * The offline capture-replay harness (libs/video/tests/replay_main.c) proved a
 * full NV4097 -> D3D12 draw pipeline: the rsx_dispatch register-file model
 * feeds an NV40 VP/FP -> HLSL decompiler and a PSO/sampler/texture engine that
 * renders real geometry into a color surface. This module lifts that engine out
 * of the harness so the LIVE FIFO consumer (yakuza/import_overrides.cpp
 * yz_rsx_method) can drive it with the game's own method stream, rendering into
 * a D3D12 present surface.
 *
 * Data flow (live):
 *   game (t1) writes NV methods to the FIFO ring
 *     -> yz_rsx_method(method, arg)                         [existing hook]
 *        -> rsx_live_draw_method(method, arg)               [this module]
 *           -> rsx_dispatch_method(...)  (register file + BEGIN/END/DRAW/FLIP)
 *              -> sink callbacks -> D3D12 PSO + draw into the flip surface
 *   flip method (0xE944) -> rsx_live_draw_present(buffer_id) -> Present()
 *
 * The whole path is gated by the RSX_DRAW env flag (see docs/FLAGS.md): when
 * unset/"0" the live draw engine is inert and the runtime keeps its existing
 * (null / clear-color) present, so this is a pure add-on with a kill switch.
 *
 * Clean-room: method numbers/semantics from envytools rnndb + Mesa nv30 +
 * psdevwiki; RPCS3 consulted only as a read-only fact oracle. No GPL code.
 *
 * Windows/D3D12 only; a no-op stub compiles elsewhere.
 */

#ifndef PS3RECOMP_RSX_LIVE_DRAW_H
#define PS3RECOMP_RSX_LIVE_DRAW_H

#include "ps3emu/ps3types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Guest-memory resolver: given an RSX location (0 = RSX local VRAM,
 * 1 = main/IO memory) and a byte offset, return a host pointer to at least
 * `min_bytes` of readable guest memory, or NULL if the region is invalid.
 * The runtime supplies this (it owns the vm_base map + the gcm local carve).
 * The replay harness supplies its own arena-backed version. */
typedef const u8* (*rsx_live_guest_ptr_fn)(void* user, u32 location, u32 offset,
                                           u32 min_bytes);

/* Whether the live draw path is enabled this run (reads RSX_DRAW once).
 * Cheap; safe to call from the hot method hook. */
int  rsx_live_draw_enabled(void);

/* Bring up the D3D12 device + swap chain bound to an existing HWND (the
 * runtime already opens the present window). Returns 0 on success. Safe to
 * call when disabled (returns 0 and stays inert). `hwnd` is an HWND cast to
 * void* to keep this header windows.h-free. */
int  rsx_live_draw_init(void* hwnd, u32 width, u32 height,
                        rsx_live_guest_ptr_fn guest_ptr, void* guest_user);

/* Seed the dispatcher's register file / transform program from a captured or
 * live initial context (optional; the live path can also just stream). */
void rsx_live_draw_seed_registers(const u32* regs, u32 count);
void rsx_live_draw_seed_transform_program(const u32* words, u32 count);
void rsx_live_draw_seed_transform_constants(const u32* words, u32 count);

/* Register a scanout buffer from sys_rsx_context_attribute(0x104). A flip's
 * argument indexes this table; it is not necessarily the current render
 * target when the frame is submitted. */
void rsx_live_draw_set_display_buffer(u32 buffer_id, u32 location, u32 offset,
                                      u32 pitch, u32 width, u32 height);

/* Feed one NV method write. No-op when disabled or uninitialized. */
void rsx_live_draw_method(u32 method, u32 arg);
/* All data words of one FIFO header at once, as they lie in guest memory
 * (rsx_dispatch_burst). */
void rsx_live_draw_burst(u32 method, int increasing, const u32* words, u32 count);
/* Whether it has started (rsx_live_draw_init) and not lost its device since:
 * rsx_live_draw_enabled only says that it is wanted. */
int rsx_live_draw_running(void);

/* Publish the FIFO bounds associated with the next flip method.  The live
 * consumer calls this only for driver-queue methods; ordinary method traffic
 * pays no extra synchronization cost. */
void rsx_live_draw_set_fifo_position(u32 get, u32 put);

/* Record an NV308A inline-to-memory write that overlaps a registered color
 * surface.  Guest memory changes are deliberately tracked separately from
 * actual D3D render-target mutations. */
void rsx_live_draw_note_inline_transfer(u32 dma, u32 offset, u32 value);
/* 1:1 NV3089 blit whose source is a live GPU surface: copy it on the GPU.
 * Addresses are location-relative byte offsets of the rect's top-left.
 * Returns 1 when handled (the guest-memory copy still runs regardless). */
int  rsx_live_draw_blit(u32 src_loc, u32 src_abs, u32 src_pitch,
                        u32 dst_loc, u32 dst_abs, u32 dst_pitch, u32 w, u32 h);
/* Scaled NV3089 blit from a live surface onto a display buffer's origin: the
 * flip presents that surface when the buffer has none of its own. */
void rsx_live_draw_note_resolve(u32 src_loc, u32 src_abs, u32 dst_loc, u32 dst_abs);
/* Scaled NV3089 resolve from a live surface into a display buffer, copied on
 * the GPU (1:1 in host pixels). Returns 1 when copied. */
int rsx_live_draw_resolve_blit(u32 src_loc, u32 src_abs, u32 src_pitch, u32 ds, u32 dt,
                               u32 dst_loc, u32 dst_abs, u32 dst_pitch,
                               u32 out_x, u32 out_y, u32 out_w, u32 out_h);

/* Block until the GPU finishes all queued draws (RSX SET_REFERENCE / sync
 * fence). Mirrors RPCS3 nv406e::set_reference's sync() so REF advances only
 * after the GPU has really caught up. */
void rsx_live_draw_flush(void);

/* Present the given display buffer id (called from the flip path). */
void rsx_live_draw_present(u32 buffer_id);

/* Movie playback: while on, the guest method stream is ignored so a host-decoded
 * movie can own the window without the guest's draws racing g.list. */
void rsx_live_draw_set_movie_mode(int on);

/* Present a host-decoded RGBA8 frame (w*h*4, row pitch w*4) straight to the
 * swap-chain backbuffer. Call from one thread with movie mode on. */
void rsx_live_draw_present_rgba(const uint8_t* rgba, u32 w, u32 h);

/* Overlay hook: called on the present thread for every presented frame,
 * after the frame has been copied into the swap-chain backbuffer and before
 * the Present. The backbuffer is in RENDER_TARGET state and bound as the only
 * render target; `device` is the ID3D12Device, `queue` the ID3D12CommandQueue,
 * `list` the open ID3D12GraphicsCommandList, `rtv` the backbuffer's RTV CPU
 * handle (D3D12_CPU_DESCRIPTOR_HANDLE.ptr), `format` its DXGI_FORMAT. The
 * list is submitted and reset right after, so the hook may change any list
 * state (root signature, heaps, viewport). A port's in-game menu draws here.
 * NULL (the default) skips it. */
typedef void (*rsx_live_overlay_fn)(void* device, void* queue, void* list,
                                    unsigned long long rtv, unsigned format,
                                    u32 width, u32 height);
void rsx_live_draw_set_overlay(rsx_live_overlay_fn fn);

/* Graphics settings a port exposes (its engine menu).
 * Render scale: colour and depth surfaces are created this many times their
 * guest size (1-4, 1 = the PS3's own resolution). Read once, at init: call
 * before rsx_live_draw_init; the active value comes back from _get.
 * Post AA: 0 off, 1 FXAA, 2 SMAA 1x over the presented image (live; SMAA
 * runs on the game's image only, not on movies).
 * Async shaders: 1 builds new shaders/PSOs on worker threads and skips the
 * draws that need them until they are ready (no hitch the first time an
 * effect appears); 0 builds them on the present thread (live). */
void rsx_live_draw_set_render_scale(u32 scale);
u32  rsx_live_draw_get_render_scale(void);
void rsx_live_draw_set_post_aa(int mode);
/* Ultrawide: the aspect ratio to present at (0 or 16:9 = original). Read
 * once, at init, like the render scale. Canvas-sized surfaces are made wider
 * by aspect / (16/9); the port widens the game's projection to match. _get
 * returns the active aspect after init. LD_ASPECT overrides. */
void rsx_live_draw_set_aspect(float aspect);
float rsx_live_draw_get_aspect(void);
void rsx_live_draw_set_async_shaders(int enabled);
/* Anisotropic filtering: max anisotropy 1 (off), 2, 4, 8 or 16 for the
 * game's mip-mapped, linearly filtered textures (live; the sampler cache is
 * rebuilt at the next frame boundary). Sharpening: 0-100 % contrast-adaptive
 * sharpening of the presented game image (live; movies are not sharpened). */
void rsx_live_draw_set_anisotropy(u32 level);
void rsx_live_draw_set_sharpening(u32 percent);
/* HDR output: when enabled, frames go to the window as HDR (scRGB): the
 * game's picture at paper white, its highlights stretched towards the peak
 * (highlightPercent of the way, 0-100), the HUD and the engine overlay left
 * at paper white. Live; the window must be on a display with Windows' HDR
 * on to look right. When HDR is on as the renderer starts, the game's 8-bit
 * surfaces are FP16 and its real values above white are tone mapped to the
 * peak instead (RenoDX's PsychoV), before the game draws its UI;
 * highlightPercent is not used then. Turned on later, it is the stretched picture until the next start. _get_hdr_status:
 * -1 not known yet, else bit 0 = the window's display has HDR on, bit 1 =
 * frames are going out as HDR, bit 2 = the game's surfaces are FP16;
 * displayPeakNits gets the peak the display reports (0 if unknown). */
void rsx_live_draw_set_hdr(int enabled, u32 peakNits, u32 paperWhiteNits, u32 highlightPercent);
int rsx_live_draw_get_hdr_status(u32* displayPeakNits);
/* peakNits / paperWhiteNits 0 = automatic: the display's reported peak, and
 * Windows' SDR content brightness (what SDR games are shown at, so the
 * picture matches HDR off). _get_hdr_levels: the levels in use, and Windows'
 * SDR content brightness (0 unknown). */
void rsx_live_draw_get_hdr_levels(u32* peakInUse, u32* paperWhiteInUse, u32* windowsSdrWhite);
/* Texture detail: a mip bias in hundredths of a level, 0 (the game's
 * choice) down to -200, for the same textures as anisotropic filtering
 * (live, like it). Negative picks finer mip levels: sharper surfaces in the
 * distance. */
void rsx_live_draw_set_texture_lod_bias(int hundredths);
/* Ultrawide HUD layout: 0 stretched across the widened picture (as the game
 * draws it), 1 centred -- the 2D overlay drawn at its own proportions in the
 * middle 16:9, full-screen passes still covering everything -- or 2 edges:
 * as centred, but the corner groups (Folklore's map, gauges and hints) moved
 * out towards the screen's edges, by 0-100 % of the way (_set_hud_edge).
 * Both live. */
void rsx_live_draw_set_hud_layout(int mode);
void rsx_live_draw_set_hud_edge(int percent);
/* Soft shadows: 0 the game's stencil shadow edges, 1 soft, 2 softer (the
 * shadow quad's stencil test made into a mask and blurred; live), 3
 * contact-hardening (the edge as wide as rays to the shadow light say: sharp
 * where a character touches the ground, wider further away; softer where the
 * ray traced light or ray traced ambient occlusion has no structure of the
 * scene, as without either of them). */
void rsx_live_draw_set_shadow_softness(int level);
/* Soft-edged cut-outs: grass, leaves and fences (alpha-tested, nothing
 * blended) with their edges anti-aliased by coverage instead of cut per
 * pixel (rsx_fp_apply_alpha_coverage). 1 on, 0 the game's hard edges. Live:
 * pipelines are rebuilt as they are next drawn. */
void rsx_live_draw_set_soft_cutouts(int enabled);
/* Full-resolution effects: 3D passes the game draws into surfaces smaller
 * than the screen (the water reflections) drawn at the render scale. Live. */
void rsx_live_draw_set_full_res_effects(int enabled);
/* Screen-width scene buffer: from a render scale of 2, the 2x-wide
 * anti-aliasing surfaces (Folklore's 2560x720 scene) and their depth at half
 * the horizontal render scale, so the scene costs what the screen does.
 * Read when the first surface is made: set it before the game starts. */
void rsx_live_draw_set_scene_screen_width(int enabled);

/* NVIDIA DLSS (rsx_live_draw_dlss.h): 0 off, 1 DLAA, 2 Quality, 3 Balanced,
 * 4 Performance, 5 Ultra Performance. The 3D scene is drawn smaller and
 * rebuilt at the render scale's size, antialiased, before the UI. Taken at
 * init; needs a runtime built with the DLSS SDK, nvngx_dlss.dll beside the
 * executable and an RTX card, and is off without them. */
void rsx_live_draw_set_dlss(int mode);
/* 1 while it is in use. `status`: one line about it for a menu, "" before
 * the renderer has started. */
int rsx_live_draw_get_dlss(const char** status);
/* NVIDIA DLSS frame generation (rsx_live_draw_framegen.h): before each of the
 * game's frames the display gets one made from it and the one before, so 60
 * frames a second are seen as 120. Live. Needs DLSS in use, an RTX 40 or 50
 * card, nvngx_dlssg.dll beside the executable, and a display with room for two
 * pictures a frame. `framesPerSecond`: what the game is set to, 0 for as fast
 * as it goes; NVIDIA Reflex holds it there, in step with the display. */
void rsx_live_draw_set_frame_generation(int enabled, u32 framesPerSecond);
/* 1 while frames are being made. `status`: one line about it for a menu;
 * `shownPerSecond`: pictures the display got, made ones included. */
int rsx_live_draw_get_frame_generation(const char** status, double* shownPerSecond);
/* What holds the game to its frame rate: its own limiter; NVIDIA Reflex, which
 * has it wait before it reads the controller instead of letting finished frames
 * wait for the display; or that and the frame warp, which turns every finished
 * picture to where the camera is when it is seen (rsx_live_draw_warp.h; needs
 * DLSS in use and rsx_live_draw_set_camera_source). Live. Frame generation
 * always has Reflex. _get_: 1 while Reflex is at work; `status` as above. */
typedef enum rsx_live_draw_limiter
{
    RSX_LIMITER_BUILT_IN = 0,
    RSX_LIMITER_REFLEX = 1,
    RSX_LIMITER_REFLEX_WARP = 2,
} rsx_live_draw_limiter;
void rsx_live_draw_set_frame_limiter(int limiter);
int rsx_live_draw_get_frame_limiter(const char** status);
/* Whether Reflex is at work: a title's own limiter should let its frames go, and
 * says with rsx_live_draw_note_limiter, every time it is asked, that the loop
 * it is in has one. Loops without one keep the pace they had. */
int rsx_live_draw_frame_paced(void);
void rsx_live_draw_note_limiter(void);
/* The runtime's (cellGcmSys.c): the game has issued flip `flip`; it is about to
 * begin the frame that ends with it; whether that frame is held by the
 * limiter rather than by the vblank. */
void rsx_live_draw_frame_ready(u32 flip);
#include "rsx_live_draw_camera.h"   /* rsx_live_draw_set_camera_source */
void rsx_live_draw_frame_starts(u32 flip);
int rsx_live_draw_flip_paced(u32 flip);
/* Before the window goes away or the process ends: nothing more is shown. */
void rsx_live_draw_stop_display(void);
/* HLSL for shading the 3D scene right before DLSS takes it, so that its noise
 * is smoothed out over the frames with everything else; NULL for none. It
 * defines
 *     float rsx_scene_shade(uint2 pixel, float2 coordinate, float turn)
 * which returns what to multiply the display-encoded colour by, and may read
 * Texture2D<float4> sceneDepth (0 near - 1 far, in x), as large as the scene.
 * `coordinate` is 0-1 across it, `turn` 0-1 and different every frame. The
 * text must stay valid. Without DLSS it is not used: a replacement of the
 * resolve (rsx_live_draw_set_ps_replacement) has LD_SCENE_UPSCALED defined
 * when the scene it reads has been through all of this. */
void rsx_live_draw_set_scene_shade(const char* hlsl);
/* Intel's XeGTAO (rsx_live_draw_ao.h): ambient occlusion over the solid part
 * of the 3D scene, worked out from its depth and applied before its smoke,
 * glows and shadows are drawn over it. `radius`: how far surfaces darken each
 * other, in the units the title's world is made in (about half a metre is
 * right); 0 for none. It goes out between the distances `fadeFrom` and
 * `fadeTo`, or not at all when they are the same. Live. A replacement of the
 * resolve has LD_SCENE_OCCLUDED defined when the scene it reads has been
 * through this, so that it need not shade it again. */
void rsx_live_draw_set_gtao(float radius, float fadeFrom, float fadeTo);
/* The same by rays through the scene (rsx_rtgi_occlude.hlsl), while a radius is
 * set with the call above: they also meet what the picture does not show, and
 * grass and leaves. Where there is nothing for rays to go through (comic pages,
 * menus) it stays XeGTAO. Live when the traced light below was on as the game
 * started, or this; needs what that needs. _get_: 1 when it can be used now;
 * `status`: why not. */
void rsx_live_draw_set_rtao(int enabled);
int rsx_live_draw_get_rtao(const char** status);
/* NVIDIA DLSS Ray Reconstruction in place of DLSS's own upscaling, while the
 * traced light below is on: every pixel sends a ray of its own for the light
 * from everywhere and one to the sun, and DLSS takes out the noise. That light
 * has what is close by in it, so there is no ambient occlusion over it, the
 * scene shade above included. What else reads the scene (the bloom) gets it
 * without the noise. Where a picture does not go through DLSS (comic pages) and
 * where the light is painted on it stays as it is without this. Live. _get_: 1
 * while it runs; `status`: what it does or lacks. */
void rsx_live_draw_set_reconstruction(int enabled);
int rsx_live_draw_get_reconstruction(const char** status);
/* Mirrored rays (rsx_rtgi_reflect.hlsl): surfaces whose shader looks its
 * reflection up in a cube map, which nothing that is really there is in, show
 * what a ray meets there instead: people always, what stands still where it is
 * brighter than the cube map; where a ray meets nothing the game's own stays.
 * While the traced light below or the occlusion by rays takes the scene in; it
 * does not start them. Live. */
void rsx_live_draw_set_reflections(int enabled);

/* Light by rays (rsx_live_draw_rt.h; NVIDIA RTXGI): 0 off; 1 the light that
 * comes from the sky and off the surfaces around a place, instead of the game's
 * one ambient colour; 2 also the shadows of the light from far away. Needs a
 * card with ray tracing and a build with RTXGI. Whether it is on at all is
 * settled when the renderer starts; after that the level may change at any
 * time. */
void rsx_live_draw_set_rtgi(int level);
/* 1 while it can be used; otherwise `status` says why not, and is empty when it
 * only takes a new start, because it was off at this one. */
int rsx_live_draw_get_rtgi(const char** status);
/* Repeat draws: a draw whose state is the previous draw's apart from its
 * transform constants reuses that draw's upload, pipeline and tables (1, the
 * default) or goes through the whole draw path again (0). Live. */
void rsx_live_draw_set_repeat_draws(int enabled);
/* Pixel shader replacements: a fragment program whose translated HLSL (as
 * LD_HLSL_DUMP writes it) hashes to `sourceHash` is built from `hlsl` instead
 * -- a title's own better version of one of its effects. The hash is the
 * 64-bit FNV-1a of the text from "cbuffer PSConstants" on, with each
 * "rsx_tex[N]" read as "rsx_texN", so it does not change with which texture
 * units hold cube maps. `hlsl` must stay valid; NULL removes the entry. Applies to shaders
 * built after the call, so set it before the first frame. Up to 16. */
void rsx_live_draw_set_ps_replacement(u64 sourceHash, const char* hlsl);
/* Texture pack: replacement textures (DDS files named by the key the
 * texture dump gives them) from this folder and the folders under it; NULL
 * or "" for none. Read when the first texture is decoded, so set it before
 * the first frame; later calls change nothing until the next launch. */
void rsx_live_draw_set_texture_pack(const char* folder);
/* Whether a texture pack is in use, and its files: found in the folder,
 * replacing a texture so far, and unusable (the log says why). */
int  rsx_live_draw_get_texture_pack_stats(u32* filesFound, u32* filesInUse, u32* filesBroken);
/* Background shader builds queued now, built so far, and draws skipped while
 * waiting for one (for a performance overlay). */
void rsx_live_draw_get_shader_stats(u32* pending, u32* built, u32* skipped_draws);

/* Count of REAL game frames the live-draw engine has presented (the game's own
 * 0xE944 flips carrying accumulated draws) -- distinct from the null backend's
 * per-vblank "flips" present count, which keeps ticking even when t1 has stalled
 * and stopped producing. Cheap; safe to poll from the title path. */
u32  rsx_live_draw_get_frames(void);

/* Profile-only access to the host thread that consumes the live FIFO and
 * presents game frames. Returns NULL outside the instrumented sampler build.
 * The opaque handle keeps windows.h out of this public header. */
void* rsx_live_draw_get_present_thread_handle(void);

/* Draws in the last completed frame (title-bar telemetry). */
u32  rsx_live_draw_get_last_draws(void);

/* The size the game's frames are drawn at (the guest size times the render
 * scale, widened for a wider aspect) and the window's back buffer, for the
 * title bar. Returns 0 (sizes left alone) before the engine is up. */
int  rsx_live_draw_get_render_size(u32* renderWidth, u32* renderHeight, u32* outputWidth, u32* outputHeight);

/* Informational rolling presented FPS for the window title. The benchmark
 * recomputes its selected interval from the preserved raw QPC samples. */
double rsx_live_draw_get_present_fps(void);

/* End-only persistence hook used by the window-close path. Safe to call more
 * than once; it writes the fixed QPC ring at most once per renderer run. */
void rsx_live_draw_dump_present_samples(void);

/* Bounded live AUTH diagnostic. The null-backend window starts it from a
 * private WM_APP message immediately before New Game is confirmed. */
#define RSX_LIVE_DRAW_WM_A010_PROBE (0x8000u + 0x2A0u)
void rsx_live_draw_a010_probe_begin(void);

/* Supply/clear a010's reconstructed view-projection matrix. The live backend
 * uses it only when a draw's c108..c111 rows are NaNs, preserving finite
 * constant uploads and all rendering outside the scoped AUTH repair. */
void rsx_live_draw_set_a010_camera_matrix(const float* matrix16);
int  rsx_live_draw_a010_probe_active(void);
/* Becomes true after the first real orphanage character mesh has reached the
 * live draw sink. AUTH playback uses this to avoid outrunning asynchronous
 * model submission while the scene is still visually empty. */
int  rsx_live_draw_a010_world_ready(void);

/* Offline differential-test hook.  Dumps one tracked render surface without
 * changing its state/lifetime contract.  The production title never calls
 * this; capture replay uses it to compare the live backend against the
 * independent replay renderer at the same guest surface boundary. */
int  rsx_live_draw_debug_dump_surface(u32 location, u32 offset,
                                      const char* path);

/* Release all D3D12 resources. */
void rsx_live_draw_shutdown(void);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_LIVE_DRAW_H */
