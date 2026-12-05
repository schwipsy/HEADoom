/*
** hw_sprites.cpp
**
** Sprite/Particle rendering
**
**---------------------------------------------------------------------------
**
** Copyright 2002-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#include "p_local.h"
#include "p_maputl.h"
#include "p_effect.h"
#include "g_level.h"
#include "doomstat.h"
#include "r_defs.h"
#include "r_sky.h"
#include "r_utility.h"
#include "a_pickups.h"
#include "a_corona.h"
#include "d_player.h"
#include "g_levellocals.h"
#include "events.h"
#include "actorinlines.h"
#include "r_data/r_vanillatrans.h"
#include "matrix.h"
#include "models.h"
#include "vectors.h"
#include "texturemanager.h"
#include "decallib.h"
#include "basics.h"
#include "d_net.h"

#include "hw_models.h"
#include "hwrenderer/scene/hw_drawstructs.h"
#include "hwrenderer/scene/hw_drawinfo.h"
#include "hwrenderer/scene/hw_fakeflat.h"
#include "hwrenderer/scene/hw_portal.h"
#include "flatvertices.h"
#include "earcut.hpp"
#include "hw_cvars.h"
#include "hw_clock.h"
#include "hw_lighting.h"
#include "a_dynlight.h"
#include "hw_material.h"
#include "hw_dynlightdata.h"
#include "hw_lightbuffer.h"
#include "hw_renderstate.h"
#include "quaternion.h"

#include "p_visualthinker.h"

extern TArray<spritedef_t> sprites;
extern TArray<spriteframe_t> SpriteFrames;
extern uint32_t r_renderercaps;

const float LARGE_VALUE = 1e19f;
const float MY_SQRT2    = 1.41421356237309504880; // sqrt(2)

EXTERN_CVAR(Bool, r_debug_disable_vis_filter)
EXTERN_CVAR(Float, transsouls)
EXTERN_CVAR(Float, r_sprite_distance_cull)
float hw_GlowDistanceFade(const DVector3& pos, float radius, const DVector3& viewpos);	// hw_dynlightdata.cpp
float HC_FakeLightNow(DObject *glow, double ticfrac);	// a_dynlight.cpp: flicker/off of the light a glow came from
static FName NAME_HC_FakeLight("HC_FakeLight");
#include <mutex>
#include <vector>
#include <algorithm>
CVAR(Float, splitscreen_spritedist, 0.6f, CVAR_ARCHIVE)
// 0 off, 1 only in splitscreen, 2 always (Low presets): far particles are drawn every other one
CVAR(Int, r_particlethin, 1, CVAR_ARCHIVE)
// Particles and visual thinkers fade out towards this distance and are not drawn past it (0 = no limit)
CVAR(Float, r_particledrawdist, 2000.f, CVAR_ARCHIVE)
extern bool hw_SplitscreenActive;
extern float hw_SplitScale;
EXTERN_CVAR(Float, r_actorspriteshadowalpha)
EXTERN_CVAR(Float, r_actorspriteshadowfadeheight)
EXTERN_CVAR(Bool, r_dynlights)

// HEADoom fake lights: with dynamic lights off and the mod's hc_fakelights on, sprites get
// hc_fakelights_actorlight of extra white light (0.2 = +20%), plus hc_fakelights_glowlight of the
// color of each fake light near them, fading with 3D distance like a dynamic light (HC_FakeGlows, a_dynlight.cpp).
// Added through the sprite light channel dynamic lights use (shader: color + dynlight).
// CVARINFO cvars, looked up once.
extern TArray<float> HC_FakeGlows;
extern TArray<DObject *> HC_FakeGlowObjs;	// same order: the glow each entry is (flicker, a_dynlight.cpp)
float HC_FakeLightNow(DObject *glow, double ticfrac);
// HEADoom sprite shadows. Every shadow lies on the floor (CreateVertices, shadowK = 1), feet at the base.
// - Default shadow: fixed world direction and sun height (hc_shadows_angle / _pitch indoors, hc_shadows_skyangle /
//   _skypitch under a sky ceiling; MAPINFO hc_shadowangle etc. override per map). It does not turn with the view.
// - Light shadows: up to hc_shadows_max lights near the thing each cast one, pointing away from the light and longer the
//   lower the light; each one's alpha follows how close the thing is to that light. The default shadow fades by the
//   strongest of them. Under a sky with sector light >= hc_shadows_skylevel only the sky shadow is drawn.
// Lights: with dynamic lights on, the ones touching the thing's section (moving ones too, not its own); else the still
// lights from HC_ShadowLights (shadowlights.zc). shortcut: no wall check, a light behind a wall still casts.
extern TArray<float> HC_ShadowLights;
struct HCShadow { float dx, dy, len, a; const void *id = nullptr; };
// Four generations of eight lights can overlap during a nine-tic fade.
static constexpr int HC_ShadowSlots = 36;
static thread_local HCShadow hc_shadow[HC_ShadowSlots];
static thread_local int hc_nshadow;

enum { SH_LIGHTS, SH_STR, SH_MAXST, SH_ALPHA, SH_BLOBALPHA, SH_ANG, SH_PITCH, SH_SKYANG, SH_SKYPITCH, SH_SKYLEVEL, SH_MAX, SH_MODE, SH_BLOB, SH_FADEH, SH_PLAYER, SH_MODELS, SH_BLOBDIST, SH_ONEDIST, SH_LIGHTDIST, SH_MAXDIST, SH_FADEDIST, SH_BEHIND, SH_SPLIT, SH_BLOBONLY, SH_BLOBFRAC, SH_N };

static struct
{
	FBaseCVar *cv[SH_N] = {};
	float v[SH_N] = {};
	float splitf = 1;	// splitscreen distance factor (HC_ShadowSetup)
	float trig[2][3] = {};	// indoor, sky: cos, sin, length per height
	float key[2][2] = { { 1e9f, 1e9f }, { 1e9f, 1e9f } };
} HC_ShCfg;

// Once per frame (HWDrawInfo::RenderBSP), not per shadow; render threads only read HC_ShCfg.
bool HW_ModelShadowTooLarge(AActor *thing, FSpriteModelFrame *frame);
void HW_UpdateVisualHeight(AActor *thing, FSpriteModelFrame *smf);
double HW_LodDistance(AActor *thing);	// hw_bsp.cpp
EXTERN_CVAR(Int, splitscreen_players)
static uint32_t hc_shframe;	// HC_ShadowClip cache age; set before render threads start
void HC_ShadowSetup(FLevelLocals *Level)
{
	static uint64_t lastft;
	static bool initialized;
	auto &C = HC_ShCfg;
	// Portal and split views share the frame settings. Sky angles can still vary by level.
	if (!initialized || screen->FrameTime != lastft)
	{
		initialized = true;
		lastft = screen->FrameTime;
		hc_shframe++;
		static const char *names[SH_N] = { "hc_shadows_lights", "hc_shadows_strength", "hc_shadows_maxstretch", "hc_shadows_alpha", "hc_shadows_blobalpha", "hc_shadows_angle",
			"hc_shadows_pitch", "hc_shadows_skyangle", "hc_shadows_skypitch", "hc_shadows_skylevel", "hc_shadows_max", "hc_shadows_mode", "hc_shadows_blobsize", "hc_shadows_fadeheight", "hc_shadows_player", "hc_shadows_models", "hc_shadows_blobdist",
			"hc_shadows_onedist", "hc_shadows_lightdist", "hc_shadows_maxdist", "hc_shadows_fadedist", "hc_shadows_behinddist", "hc_shadows_splitdist", "hc_shadows_blobonly", "hc_shadows_blobfrac" };
		static const float defs[SH_N] = { 1, 1, 2, 0.3f, 1.f, 45, 40, 135, 40, 180, 3, 2, 1.2f, 128, 1, 1, 800, 600, 700, 1000, 200, 300, 0.8f, 0, 0.2f };	// same as CVARINFO
		for (int k = 0; k < SH_N; k++)
		{
			if (k == SH_MODE || k == SH_PLAYER) continue;
			if (!C.cv[k]) C.cv[k] = FindCVar(names[k], nullptr);
			C.v[k] = !C.cv[k] ? defs[k] : (k == SH_LIGHTS || k == SH_BLOBONLY) ? (C.cv[k]->GetGenericRep(CVAR_Bool).Bool ? 1.f : 0.f) : C.cv[k]->GetGenericRep(CVAR_Float).Float;
		}
		C.v[SH_MODE] = float(hcSplitGraphics.ShadowMode);
		C.v[SH_PLAYER] = hcSplitGraphics.PlayerShadows ? 1.f : 0.f;
		C.splitf = 1;
		if (hcSplitGraphics.ExtraPlayers > 0)
		{
			const float f = C.splitf = powf(clamp(C.v[SH_SPLIT], 0.1f, 1.f), float(hcSplitGraphics.ExtraPlayers));
			for (int k : { SH_BLOBDIST, SH_ONEDIST, SH_LIGHTDIST, SH_MAXDIST, SH_FADEDIST, SH_BEHIND }) C.v[k] *= f;
		}
	}
	const float *mi = Level->info ? Level->info->hcShadow : nullptr;
	for (int sky = 0; sky < 2; sky++)
	{
		float a = C.v[sky ? SH_SKYANG : SH_ANG], pt = C.v[sky ? SH_SKYPITCH : SH_PITCH];
		if (mi && !std::isnan(mi[sky * 2])) a = mi[sky * 2];
		if (mi && !std::isnan(mi[sky * 2 + 1])) pt = mi[sky * 2 + 1];
		if (a == C.key[sky][0] && pt == C.key[sky][1]) continue;	// trig only when a value changed
		C.key[sky][0] = a; C.key[sky][1] = pt;
		const double ar = a * (M_PI / 180), pr = clamp(pt, 5.f, 90.f) * (M_PI / 180);
		C.trig[sky][0] = (float)cos(ar); C.trig[sky][1] = (float)sin(ar); C.trig[sky][2] = (float)(cos(pr) / sin(pr));
	}
}

// How much of a floor shadow from (x, y) along (tx, ty) stays on its floor, 0..1. It ends at a wall (one-sided line,
// closed sector, or a floor over 24 higher) and at a drop (the floor past a line more than 3 lower), so it does not
// hang in the air past a ledge or show in the next room. Blockmap lines near the shadow only. No validcount: this
// runs on render threads; a line tested twice is harmless. 3D floors count through the floor past the line.
CVAR(Bool, hc_shadowcut, true, 0)	// ledge/wall cuts on; off to measure their cost
static float HC_ShadowClipRaw(FLevelLocals *Level, double x, double y, double z, double tx, double ty, bool dropsOnly, int &wall)
{
	wall = -1;
	auto &bm = Level->blockmap;
	const int bx0 = bm.GetBlockX(min(x, x + tx)), bx1 = bm.GetBlockX(max(x, x + tx));
	const int by0 = bm.GetBlockY(min(y, y + ty)), by1 = bm.GetBlockY(max(y, y + ty));
	double best = 1;
	for (int by = by0; by <= by1; by++)
		for (int bx = bx0; bx <= bx1; bx++)
		{
			if (!bm.isValidBlock(bx, by)) continue;
			for (int *l = bm.GetLines(bx, by); *l != -1; l++)
			{
				line_t *ld = &Level->lines[*l];
				const double dx = ld->Delta().X, dy = ld->Delta().Y, den = tx * dy - ty * dx;
				if (fabs(den) < 1e-6) continue;
				const double ox = ld->v1->fX() - x, oy = ld->v1->fY() - y;
				const double t = (ox * dy - oy * dx) / den, u = (ox * ty - oy * tx) / den;
				if (t <= 0 || t >= best || u < 0 || u > 1) continue;
				bool cut = !ld->backsector && !dropsOnly;
				if (ld->backsector)
				{
					sector_t *far = P_PointOnLineSidePrecise(x, y, ld) ? ld->frontsector : ld->backsector;
					const DVector2 ip(x + tx * t, y + ty * t);
					const double ff = NextLowestFloorAt(far, ip.X, ip.Y, z + 1), fc = far->ceilingplane.ZatPoint(ip);	// 3D floors count (a desk or ledge made of one)
					cut = ff < z - 3 || (!dropsOnly && (ff > z + 24 || fc - ff < 1));
					if (cut) { best = t; wall = ff < z - 3 ? -1 : *l; }
					continue;
				}
				if (cut) { best = t; wall = *l; }
			}
		}
	return (float)best;
}
// Cached HC_ShadowClipRaw: a shadow that moved less than 2 units reuses its cut, and each cut is redone every 2-5
// frames (spread by its hash, so they do not all come due together) so lifts and doors still move the cut.
// shortcut: a cut can lag up to 5 frames behind moving floors and 2 units behind its actor; key per render thread.
CVAR(Int, hc_shadowcut_frames, 5, 0)	// longest reuse in frames; 1 = every frame (no cache)
// wall: the wall line the shadow stopped at (B13: the shadow folds up it), -1 at a drop or no cut
float HC_ShadowClip(FLevelLocals *Level, double x, double y, double z, double tx, double ty, bool dropsOnly = false, int *wall = nullptr)
{
	if (wall) *wall = -1;
	if (!Level->blockmap.blockmaplump || !hc_shadowcut || HC_ShCfg.v[SH_MODE] < 1.5f) return 1;	// cuts: Complex only
	struct E { FLevelLocals *lv; int32_t k[5]; uint32_t at; float cut; int wall; };
	static thread_local E cache[4096];
	const int32_t k[5] = { int32_t(floor(x * 0.5)), int32_t(floor(y * 0.5)), int32_t(floor(z * 0.5)) * 2 + dropsOnly, int32_t(floor(tx * 0.5)), int32_t(floor(ty * 0.5)) };
	uint32_t h = 2166136261u;
	for (int32_t v : k) h = (h ^ uint32_t(v)) * 16777619u;
	E &e = cache[(h ^ (h >> 12)) & 4095];
	const int maxf = hc_shadowcut_frames;
	if (maxf > 1 && e.lv == Level && !memcmp(e.k, k, sizeof k) && hc_shframe - e.at < uint32_t(2 + int(h >> 28) % max(1, maxf - 1)))
	{
		if (wall) *wall = e.wall;
		return e.cut;
	}
	e.lv = Level; memcpy(e.k, k, sizeof k); e.at = hc_shframe;
	e.cut = HC_ShadowClipRaw(Level, x, y, z, tx, ty, dropsOnly, e.wall);
	if (wall) *wall = e.wall;
	return e.cut;
}
// Does a light reach this thing? The straight line from the light to the thing's middle, through the blockmap: one-sided
// lines and openings it passes over or under block it, so a light behind a wall seen through a small hole casts no shadow.
// The first 16 units from the light are free (lamps in wall or ceiling recesses). Cached per thing and light, redone every
// 4-11 frames (spread by hash) or when either moves 8 units. Render threads: no validcount, a line tested twice is harmless.
// shortcut: middle ray only (a light that sees only a head over a wall casts none); 3D floors do not block. hc_shadowsight 0 = off.
CVAR(Bool, hc_shadowsight, true, 0)
static bool HC_LightSeesRaw(FLevelLocals *Level, double lx, double ly, double lz, double px, double py, double pz)
{
	auto &bm = Level->blockmap;
	const double tx = px - lx, ty = py - ly, len = sqrt(tx * tx + ty * ty);
	if (len < 16) return true;
	const double t0 = 16 / len;
	const int bx0 = bm.GetBlockX(min(lx, px)), bx1 = bm.GetBlockX(max(lx, px));
	const int by0 = bm.GetBlockY(min(ly, py)), by1 = bm.GetBlockY(max(ly, py));
	for (int by = by0; by <= by1; by++)
		for (int bx = bx0; bx <= bx1; bx++)
		{
			if (!bm.isValidBlock(bx, by)) continue;
			for (int *l = bm.GetLines(bx, by); *l != -1; l++)
			{
				line_t *ld = &Level->lines[*l];
				const double dx = ld->Delta().X, dy = ld->Delta().Y, den = tx * dy - ty * dx;
				if (fabs(den) < 1e-6) continue;
				const double ox = ld->v1->fX() - lx, oy = ld->v1->fY() - ly;
				const double t = (ox * dy - oy * dx) / den, u = (ox * ty - oy * tx) / den;
				if (t <= t0 || t >= 1 || u < 0 || u > 1) continue;
				if (!ld->backsector) return false;
				const DVector2 ip(lx + tx * t, ly + ty * t);
				const double z = lz + (pz - lz) * t;
				const double lo = max(ld->frontsector->floorplane.ZatPoint(ip), ld->backsector->floorplane.ZatPoint(ip));
				const double hi = min(ld->frontsector->ceilingplane.ZatPoint(ip), ld->backsector->ceilingplane.ZatPoint(ip));
				if (z < lo || z > hi) return false;
			}
		}
	return true;
}
static bool HC_LightSees(AActor *thing, const void *light, float lx, float ly, float lz, float px, float py, float pz)
{
	if (!hc_shadowsight || !thing->Level->blockmap.blockmaplump) return true;
	struct E { const void *th, *li; int32_t k[6]; uint32_t at; bool vis; };
	static thread_local E cache[2048];
	const int32_t k[6] = { int32_t(floorf(lx / 8)), int32_t(floorf(ly / 8)), int32_t(floorf(lz / 8)), int32_t(floorf(px / 8)), int32_t(floorf(py / 8)), int32_t(floorf(pz / 8)) };
	uint32_t h = 2166136261u ^ uint32_t(uintptr_t(thing) >> 4);
	h = (h * 16777619u) ^ uint32_t(uintptr_t(light) >> 4);
	h *= 16777619u;
	E &e = cache[(h ^ (h >> 11)) & 2047];
	if (e.th == thing && e.li == light && !memcmp(e.k, k, sizeof k) && hc_shframe - e.at < uint32_t(4 + int(h >> 28) % 8)) return e.vis;
	e.th = thing; e.li = light; memcpy(e.k, k, sizeof k); e.at = hc_shframe;
	return e.vis = HC_LightSeesRaw(thing->Level, lx, ly, lz, px, py, pz);
}

// B13: long sprite shadows fold up the wall they are cut at (CreateVertices). 0 = cut flat at the wall as before.
CVAR(Bool, hc_shadows_walls, true, CVAR_ARCHIVE)
// vertices of this sprite's strip: a long shadow has 6 (wall part, degenerate when it does not reach a wall)
static inline int HC_SpriteVerts(const HWSprite *s) { return s->shadowK > 0 && s->shadowLen > 0 ? 6 : 4; }

// hw_bsp.cpp: no shadow past hc_shadows_maxdist, nor behind the view past hc_shadows_behinddist (0 = keep)
bool HC_ShadowCulled(const DVector3 &d, DAngle yaw)
{
	const double d2 = d.LengthSquared(), md = HC_ShCfg.v[SH_MAXDIST], bd = HC_ShCfg.v[SH_BEHIND];
	if (d2 > md * md) return true;
	return bd > 0 && d2 > bd * bd && d.X * yaw.Cos() + d.Y * yaw.Sin() < 0;
}

static const char HC_SunShadow = 1, HC_SimpleShadow = 2, HC_OverheadBlob = 3, HC_DistanceBlob = 4;	// only their addresses are used: distinct values so they are never merged
static constexpr int HC_ShadowFadeTics = 9;

struct HCShadowState
{
	const AActor *actor, *camera;
	const FLevelLocals *level;
	unsigned spawnOrder;
	int seen, sample;
	struct Light { float w, x, y, z; const void *id; } lights[8];
	int count;
	bool suppress;
	int fadeCount;
	struct Fade
	{
		HCShadow shadow;
		float from;
		int start;
	} fades[HC_ShadowSlots];
};

static HCShadowState &HC_ShadowStateFor(const AActor *thing, const AActor *camera)
{
	static thread_local HCShadowState cache[1024];
	const uintptr_t hash = (uintptr_t(thing) >> 4) ^ (uintptr_t(thing) >> 14)
		^ (uintptr_t(camera) >> 5) ^ (uintptr_t(camera) >> 15);
	auto &state = cache[hash & 1023];
	const int tic = thing->Level->maptime;
	if (state.actor != thing || state.camera != camera || state.level != thing->Level
		|| state.spawnOrder != unsigned(thing->SpawnOrder) || tic < state.seen || tic - state.seen > HC_ShadowFadeTics)
	{
		state = {};
		state.actor = thing;
		state.camera = camera;
		state.level = thing->Level;
		state.spawnOrder = unsigned(thing->SpawnOrder);
		state.sample = -1;
	}
	state.seen = tic;
	return state;
}

static void HC_FadeShadows(HCShadowState &state, float frac, bool contactOnly)
{
	const int tic = state.seen;
	const int targets = hc_nshadow;
	const HCShadow *matched[HC_ShadowSlots] = {};
	for (int j = 0; j < state.fadeCount;)
	{
		const auto &fade = state.fades[j];
		if ((contactOnly && fade.shadow.id != hc_shadow[0].id)
			|| (fade.shadow.a == 0 && tic - fade.start >= HC_ShadowFadeTics))
			state.fades[j] = state.fades[--state.fadeCount];
		else
			++j;
	}
	for (int k = 0; k < targets; ++k)
	{
		const auto &target = hc_shadow[k];
		if (target.a <= 0) continue;
		int slot = 0;
		while (slot < state.fadeCount && state.fades[slot].shadow.id != target.id) ++slot;
		if (slot == state.fadeCount)
		{
			if (slot == HC_ShadowSlots) continue;
			state.fades[slot] = { { target.dx, target.dy, target.len, 0, target.id }, 0, tic };
			++state.fadeCount;
		}
		matched[slot] = &target;
	}
	for (int j = 0; j < state.fadeCount; ++j)
	{
		auto &fade = state.fades[j];
		const HCShadow *target = matched[j];
		const float a = target ? target->a : 0.f;
		const float progress = clamp(float(tic - fade.start) / HC_ShadowFadeTics, 0.f, 1.f);
		const float current = fade.from + (fade.shadow.a - fade.from) * progress;
		// follow the thing and light every frame; only a shadow fading out (no target) keeps its last projection
		if (target)
		{
			fade.shadow.dx = target->dx;
			fade.shadow.dy = target->dy;
			fade.shadow.len = target->len;
		}
		if (a != fade.shadow.a)
		{
			fade.from = current;
			fade.start = tic;
			fade.shadow.a = a;
		}
	}
	hc_nshadow = 0;
	for (int j = 0; j < state.fadeCount; ++j)
	{
		const auto &fade = state.fades[j];
		const float progress = clamp((tic - fade.start + frac) / HC_ShadowFadeTics, 0.f, 1.f);
		const float a = fade.from + (fade.shadow.a - fade.from) * progress;
		if (a > 0)
			hc_shadow[hc_nshadow++] = { fade.shadow.dx, fade.shadow.dy, fade.shadow.len, a, fade.shadow.id };
	}
}

// Fills hc_shadow (count hc_nshadow) for this thing; Process draws one shadow sprite per entry.
// vd2: squared distance to the view. Past hc_shadows_onedist only one shadow, past hc_shadows_lightdist lights are ignored.
// blobs: overhead lights may add one blob entry (len < 0, drawn with HCSHBLOB, Process); false for flattened models
static inline float HC_Smooth(float t) { return t * t * (3.f - 2.f * t); }
static void HC_Shadows(HCShadowState &state, AActor *thing, sector_t *sec, float px, float py, float floorz, float height, float vd2, bool blobs = true)
{
	hc_nshadow = 0;
	if (height <= 0) return;	// HC_ShadowSetup already ran (Process)
	auto &C = HC_ShCfg;
	const float mxs = max(0.15f, C.v[SH_MAXST]), maxn = clamp(C.v[SH_MAX], 1.f, 8.f);
	const bool sky = sec && sec->GetTexture(sector_t::ceiling) == skyflatnum;
	// strongest lights, best first
	auto &best = state.lights;
	const int keep = vd2 > C.v[SH_ONEDIST] * C.v[SH_ONEDIST] ? 1 : (int)maxn;
	// fades (2026-12-01): extra shadows fade out over the last 20% before hc_shadows_onedist, light shadows over the
	// last 25% before hc_shadows_lightdist (the sky shadow grows back as they go), instead of switching at once
	const float vd = sqrtf(vd2), od = max(C.v[SH_ONEDIST], 1.f), ld = max(C.v[SH_LIGHTDIST], 1.f);
	const float oneFade = HC_Smooth(clamp((od - vd) / (od * 0.2f), 0.f, 1.f)), lightFade = HC_Smooth(clamp((ld - vd) / (ld * 0.25f), 0.f, 1.f));
	const bool lights = C.v[SH_LIGHTS] > 0 && vd2 <= C.v[SH_LIGHTDIST] * C.v[SH_LIGHTDIST]
		&& !(sky && sec->lightlevel >= C.v[SH_SKYLEVEL]);
	const int phase = int(((uintptr_t(thing) >> 4) ^ (uintptr_t(thing) >> 12)) & 1);
	const int sample = (state.seen + phase) / 2;	// which lights cast is re-checked every 2 tics, staggered
	if (lights && state.sample != sample)
	{
		state.sample = sample;
		int &nl = state.count;
		nl = 0;
		const float cz = floorz + height * 0.5f, tz0 = (float)thing->Z() - 4.f, tz1 = (float)thing->Top() + 4.f;
		bool touching = false;
		auto consider = [&](float lx, float ly, float lz, float r, const void *id)
		{
			const float ex = px - lx, ey = py - ly;
			if (ex * ex + ey * ey < 16.f && lz > tz0 && lz < tz1) touching = true;	// a light on or in the thing: it casts none
			if (r <= 0 || fabsf(ex) >= r || fabsf(ey) >= r) return;
			const float ez = cz - lz, d2 = ex * ex + ey * ey + ez * ez;
			if (d2 >= r * r) return;
			if (!HC_LightSees(thing, id, lx, ly, lz, px, py, cz)) return;	// behind a wall (a small hole lets its light through)
			const float w = 1.f - sqrtf(d2) / r;
			if (nl == 8 && w <= best[nl - 1].w) return;
			int k = nl < 8 ? nl++ : nl - 1;
			while (k > 0 && best[k - 1].w < w) { best[k] = best[k - 1]; k--; }
			best[k] = { w, lx, ly, lz, id };
		};
		auto Level = thing->Level;
		// static light spots always (shadowlights.zc): a hybrid light past its crossfade is no dynamic light any more,
		// and dropping it there made its shadows pop at that distance
		for (unsigned i = 0; i + 3 < HC_ShadowLights.Size(); i += 4)
		{
			const float *g = &HC_ShadowLights[i];	// x, y, z, reach
			consider(g[0], g[1], g[2], g[3], g);
		}
		const int nStatic = nl;
		auto known = [&](float lx, float ly, float lz)
		{
			for (int j = 0; j < nStatic; j++)
				if (fabsf(best[j].x - lx) < 2.f && fabsf(best[j].y - ly) < 2.f && fabsf(best[j].z - lz) < 2.f) return true;
			return false;
		};
		if (r_dynlights && Level->HasDynamicLights)
		{
			const int si = thing->section ? thing->section->Index() : -1;
			if (si >= 0 && si < Level->lightlists.flat_dlist.SSize())
			{
				TMap<FDynamicLight *, std::unique_ptr<FLightNode>>::Iterator it(Level->lightlists.flat_dlist[si]);
				TMap<FDynamicLight *, std::unique_ptr<FLightNode>>::Pair *pair;
				while (it.NextPair(pair))
				{
					auto node = pair->Value.get();
					FDynamicLight *light = node ? node->lightsource : nullptr;
					if (!light || !light->pArgs || !light->pLightFlags || light->IsSubtractive() || light->target == thing || !light->ShouldLightActor(thing)) continue;
					// the player's shadow ignores lights on moving things (tracers, projectiles): no flicker under their own shots
					if (thing->player && light->target && light->target->Vel.LengthSquared() > 4) continue;
					if (known((float)light->X(), (float)light->Y(), (float)light->Z())) continue;	// already in as a static spot
					consider((float)light->X(), (float)light->Y(), (float)light->Z(), light->GetRadius(), light);
				}
			}
		}
		state.suppress = touching && !thing->player && !(thing->flags3 & MF3_ISMONSTER);	// a lamp's own light: no shadow
	}
	if (lights && state.suppress) return;
	const int nl = lights ? min(state.count, keep) : 0;
	float strongest = 0, blobA = 0;
	constexpr float STRETCH = 2.f;	// exaggerated over what the light's height gives, so it reads as cast by that light
	const float rad = max((float)thing->radius, 8.f);
	for (int k = 0; k < nl; k++)
	{
		const float ex = px - best[k].x, ey = py - best[k].y, dh = sqrtf(ex * ex + ey * ey);
		const float a = clamp(best[k].w * 3.f * C.v[SH_STR], 0.f, 1.f) * lightFade * (k > 0 ? oneFade : 1.f);	// full inside two thirds of the radius
		if (a < 0.02f) continue;
		strongest = max(strongest, a);
		const float above = best[k].z - floorz - height, len = STRETCH * dh / max(above, 8.f);	// length per height
		// light (nearly) overhead: the shadow is short and its direction jumps; it crossfades into a blob under the thing,
		// fully a blob when the light is over its middle or the shadow would be no longer than a tenth of its height
		const float b = blobs ? clamp(max((0.5f - len) / 0.4f, 1.f - dh / rad), 0.f, 1.f) : (dh < 1.f ? 1.f : 0.f);
		blobA = max(blobA, a * b);
		if (dh < 1.f || a * (1.f - b) < 0.02f || hc_nshadow >= 7) continue;
		hc_shadow[hc_nshadow++] = { ex / dh, ey / dh, height * clamp(len, 0.3f, max(0.3f, mxs)), a * (1.f - b), best[k].id };
	}
	if (blobs && blobA >= 0.02f) hc_shadow[hc_nshadow++] = { 1, 0, -rad * C.v[SH_BLOB], blobA, &HC_OverheadBlob };
	const float da = 1.f - strongest;
	if (da >= 0.02f && hc_nshadow < keep)
	{
		const float *t = C.trig[sky];
		hc_shadow[hc_nshadow++] = { t[0], t[1], height * clamp(t[2], 0.15f, mxs), da, &HC_SunShadow };
	}
}

// Grid over the floor glows: each cell lists, in glow order, the glows whose radius square touches it, so FakeLightAdd
// tests only the glows near a sprite instead of every glow in the map (it runs for every drawn sprite). Same glows in
// the same order: same light. Rebuilt when SetFakeGlows changes the list.
extern int HC_FakeGlowsGen;
static struct { int gen = -1, w = 0, h = 0; float x0 = 0, y0 = 0, cs = 256; TArray<unsigned> start, idx; } HC_GlowGrid;

static void HC_BuildGlowGrid()
{
	auto &G = HC_GlowGrid;
	G.gen = HC_FakeGlowsGen; G.w = G.h = 0; G.start.Clear(); G.idx.Clear();
	const unsigned n = HC_FakeGlows.Size() / 6;
	if (n == 0) return;
	float x0 = HC_FakeGlows[0], y0 = HC_FakeGlows[1], x1 = x0, y1 = y0;
	for (unsigned k = 0; k < n; k++)
	{
		const float *g = &HC_FakeGlows[k * 6];
		x0 = min(x0, g[0] - g[3]); y0 = min(y0, g[1] - g[3]); x1 = max(x1, g[0] + g[3]); y1 = max(y1, g[1] + g[3]);
	}
	G.cs = max(256.f, max(x1 - x0, y1 - y0) / 512.f);	// at most 512x512 cells
	G.x0 = x0; G.y0 = y0;
	G.w = int((x1 - x0) / G.cs) + 1; G.h = int((y1 - y0) / G.cs) + 1;
	auto cells = [&](const float *g, int &cx0, int &cy0, int &cx1, int &cy1)
	{
		cx0 = clamp(int((g[0] - g[3] - G.x0) / G.cs), 0, G.w - 1); cx1 = clamp(int((g[0] + g[3] - G.x0) / G.cs), 0, G.w - 1);
		cy0 = clamp(int((g[1] - g[3] - G.y0) / G.cs), 0, G.h - 1); cy1 = clamp(int((g[1] + g[3] - G.y0) / G.cs), 0, G.h - 1);
	};
	G.start.Resize(G.w * G.h + 1);
	memset(G.start.Data(), 0, G.start.Size() * sizeof(unsigned));
	int cx0, cy0, cx1, cy1;
	for (unsigned k = 0; k < n; k++)	// count per cell, then prefix sums, then fill in glow order
	{
		cells(&HC_FakeGlows[k * 6], cx0, cy0, cx1, cy1);
		for (int y = cy0; y <= cy1; y++) for (int x = cx0; x <= cx1; x++) G.start[y * G.w + x + 1]++;
	}
	for (unsigned c = 1; c < G.start.Size(); c++) G.start[c] += G.start[c - 1];
	G.idx.Resize(G.start.Last());
	TArray<unsigned> fill(G.start);
	for (unsigned k = 0; k < n; k++)
	{
		cells(&HC_FakeGlows[k * 6], cx0, cy0, cx1, cy1);
		for (int y = cy0; y <= cy1; y++) for (int x = cx0; x <= cx1; x++) G.idx[fill[y * G.w + x]++] = k;
	}
}

// hc_monsterlight: extra white light on monsters (dead ones too) while dynamic lights are on, for visibility
// (with them off, hc_fakelights_actorlight in FakeLightAdd lights every sprite instead)
static float HC_ActorLight(AActor *actor)
{
	static FBaseCVar *amt;
	if (!r_dynlights || !actor || !(actor->flags3 & MF3_ISMONSTER)) return 0;
	if (!amt) amt = FindCVar("hc_monsterlight", nullptr);
	return amt ? amt->GetGenericRep(CVAR_Float).Float : 0;
}

bool FakeLightAdd(float px, float py, float pz, float out[3])	// also lights the player's weapon (hw_weapon.cpp)
{
	static FBaseCVar *on, *amt, *glw;
	if (r_dynlights) return false;
	if (!on || !amt || !glw) { on = FindCVar("hc_fakelights", nullptr); amt = FindCVar("hc_fakelights_actorlight", nullptr); glw = FindCVar("hc_fakelights_glowlight", nullptr); }
	if (!on || !amt || !glw || !on->GetGenericRep(CVAR_Bool).Bool) return false;
	out[0] = out[1] = out[2] = amt->GetGenericRep(CVAR_Float).Float;
	const float share = glw->GetGenericRep(CVAR_Float).Float;
	if (share <= 0 || HC_FakeGlows.Size() < 6) return true;
	auto &G = HC_GlowGrid;
	if (G.gen != HC_FakeGlowsGen) HC_BuildGlowGrid();
	const float fx = (px - G.x0) / G.cs, fy = (py - G.y0) / G.cs;
	if (!(fx >= 0 && fy >= 0 && fx < G.w && fy < G.h)) return true;	// outside every glow (also NaN)
	const unsigned cell = unsigned(fy) * G.w + unsigned(fx);
	for (unsigned j = G.start[cell]; j < G.start[cell + 1]; j++)
	{
		const unsigned i = G.idx[j] * 6;
		const float *g = &HC_FakeGlows[i];	// x, y, z, radius, brightness, packed rgb
		// lit like a dynamic light lights a sprite: by the 3D distance from the light, out to its reach
		// shortcut: pz is the sprite's bottom; +32 stands for the body's middle
		float dx = px - g[0], dy = py - g[1], dz = pz + 32 - g[2], d2 = dx * dx + dy * dy + dz * dz;
		if (d2 >= g[3] * g[3]) continue;
		float k = share * g[4] * (1.f - sqrtf(d2) / g[3]) / 255.f;
		if (i / 6 < HC_FakeGlowObjs.Size()) k *= HC_FakeLightNow(HC_FakeGlowObjs[i / 6], 0);	// flickers with its light
		const uint32_t c = (uint32_t)g[5];
		out[0] += k * ((c >> 16) & 255); out[1] += k * ((c >> 8) & 255); out[2] += k * (c & 255);
	}
	return true;
}

//==========================================================================
//
// Sprite CVARs
//
//==========================================================================

CVAR(Bool, gl_usecolorblending, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Bool, gl_sprite_blend, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG);
CVAR(Int, gl_spriteclip, -1, CVAR_ARCHIVE)
CVAR(Bool, r_debug_nolimitanamorphoses, false, 0)
CVAR(Float, r_spriteclipanamorphicminbias, 0.6, CVAR_ARCHIVE)
CVAR(Float, gl_sclipthreshold, 10.0, CVAR_ARCHIVE)
CVAR(Float, gl_sclipfactor, 1.8f, CVAR_ARCHIVE)
CVAR(Int, gl_particles_style, 0, CVAR_ARCHIVE | CVAR_GLOBALCONFIG) // 0 = square, 1 = round, 2 = smooth
CVAR(Int, gl_billboard_mode, 0, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Bool, gl_billboard_faces_camera, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Bool, hw_force_cambbpref, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Bool, gl_billboard_particles, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CUSTOM_CVAR(Int, gl_fuzztype, 8, CVAR_ARCHIVE)
{
	if (self < 0 || self > 8) self = 0;
}

//==========================================================================
//
//
//
//==========================================================================

namespace
{
class ModelShadowRenderer final : public FHWModelRenderer
{
	FRenderState &state;
	VSMatrix wallModelMatrix;

	template<class Draw>
	void DrawShadow(Draw draw)
	{
		if (fold)
			state.SetSplitPlanes(floorTop, { 0, 0, 1, -LARGE_VALUE });
		draw();
		if (fold)
		{
			// Reuse the submitted pose and buffers for the wall pass.
			const VSMatrix floorModelMatrix = state.mModelMatrix;
			state.mModelMatrix = wallModelMatrix;
			state.SetSplitPlanes(wallTop, wallBottom);
			draw();
			state.mModelMatrix = floorModelMatrix;
		}
	}

public:
	bool fold = false;
	VSMatrix wall;
	FVector4 floorTop, wallTop, wallBottom;

	ModelShadowRenderer(HWDrawInfo *di, FRenderState &state, int lightIndex)
		: FHWModelRenderer(di, state, lightIndex), state(state)
	{}

	void BeginDrawModel(FRenderStyle style, int flags, const VSMatrix &objectToWorld, bool mirrored) override
	{
		FHWModelRenderer::BeginDrawModel(style, flags, objectToWorld, mirrored);
		if (fold)
		{
			wallModelMatrix = wall;
			wallModelMatrix.multMatrix(objectToWorld);
		}
	}

	void DrawArrays(int start, int count) override
	{
		DrawShadow([&] { FHWModelRenderer::DrawArrays(start, count); });
	}

	void DrawElements(int count, size_t offset) override
	{
		DrawShadow([&] { FHWModelRenderer::DrawElements(count, offset); });
	}
};
}

void HWSprite::DrawSprite(HWDrawInfo *di, FRenderState &state, bool translucent)
{
	bool additivefog = false;
	bool foglayer = false;
	int rel = fullbright ? 0 : getExtraLight();
	auto &vp = di->Viewpoint;

	if (translucent)
	{
		// The translucent pass requires special setup for the various modes.

		// for special render styles brightmaps would not look good - especially for subtractive.
		if (RenderStyle.BlendOp != STYLEOP_Add)
		{
			state.EnableBrightmap(false);
		}

		// Optionally use STYLE_ColorBlend in place of STYLE_Add for fullbright items.
		if (RenderStyle == LegacyRenderStyles[STYLE_Add] && trans > 1.f - FLT_EPSILON &&
			gl_usecolorblending && !di->isFullbrightScene() && actor &&
			fullbright && texture && !texture->GetTranslucency())
		{
			RenderStyle = LegacyRenderStyles[STYLE_ColorAdd];
		}

		state.SetRenderStyle(RenderStyle);
		state.SetTextureMode(RenderStyle);


		if (hw_styleflags == STYLEHW_NoAlphaTest)
		{
			state.AlphaFunc(Alpha_GEqual, 0.f);
		}
		else if (!texture || !texture->GetTranslucency()) state.AlphaFunc(Alpha_GEqual, gl_mask_sprite_threshold);
		else state.AlphaFunc(Alpha_Greater, 0.f);

		if (RenderStyle.BlendOp == STYLEOP_Shadow)
		{
			float fuzzalpha = 0.44f;
			float minalpha = 0.1f;

			// fog + fuzz don't work well without some fiddling with the alpha value!
			if (!Colormap.FadeColor.isBlack())
			{
				float dist = Dist2(vp.Pos.X, vp.Pos.Y, x, y);
				int fogd = GetFogDensity(di->Level, di->lightmode, lightlevel, Colormap.FadeColor, Colormap.FogDensity, Colormap.BlendFactor);

				// this value was determined by trial and error and is scale dependent!
				float factor = 0.05f + exp(-fogd * dist / 62500.f);
				fuzzalpha *= factor;
				minalpha *= factor;
			}

			state.AlphaFunc(Alpha_GEqual, gl_mask_sprite_threshold);
			state.SetColor(0.2f, 0.2f, 0.2f, fuzzalpha, Colormap.Desaturation);
			additivefog = true;
			lightlist = nullptr;	// the fuzz effect does not use the sector's light di->Level-> so splitting is not needed.
		}
		else if (RenderStyle.BlendOp == STYLEOP_Add && RenderStyle.DestAlpha == STYLEALPHA_One)
		{
			additivefog = true;
		}
	}
	else if (modelframe == nullptr)
	{
		// This still needs to set the texture mode. As blend mode it will always use GL_ONE/GL_ZERO
		state.SetTextureMode(RenderStyle);
		state.SetDepthBias(-1, -128);
	}
	const bool hcShadow = actor && index < 0;	// HEADoom shadows (index -1/-2): black, light only multiplies it, so no light lookups
	const bool steady = particle || (actor && (actor->ObjectFlags & OF_ClientSide));
	if (hcShadow || steady) state.SetDynLight(0, 0, 0);
	if (RenderStyle.BlendOp != STYLEOP_Shadow)
	{
		if (!hcShadow && !steady && di->Level->HasDynamicLights && !di->isFullbrightScene() && !fullbright)
		{
			if (dynlightindex == -1)	// only set if we got no light buffer index. This covers all cases where sprite lighting is used.
			{
				float out[3] = {};
				di->GetDynSpriteLight(gl_light_sprites ? actor : nullptr, gl_light_particles ? particle : nullptr, out);
				const float a = HC_ActorLight(actor);
				state.SetDynLight(out[0] + a, out[1] + a, out[2] + a);
			}
		}
		if (!hcShadow && !steady && !di->isFullbrightScene() && !fullbright)
		{
			float out[3];
			const float a = HC_ActorLight(actor);
			if (FakeLightAdd(x, y, min(z1, z2), out)) state.SetDynLight(out[0] + a, out[1] + a, out[2] + a);
			else if (a > 0 && !(di->Level->HasDynamicLights && dynlightindex == -1)) state.SetDynLight(a, a, a);
		}
		if (actor && trans > 1.f && actor->GetClass()->TypeName == NAME_HC_FakeLight)	// floor glow past twice as bright (Process)
			state.SetDynLight(trans - 1.f, trans - 1.f, trans - 1.f);
		sector_t *cursec = actor ? actor->Sector : particle ? particle->subsector->sector : nullptr;
		if (cursec != nullptr)
		{
			const PalEntry finalcol = fullbright
				? ThingColor
				: ThingColor.Modulate(cursec->GetRenderSpecialColor(sector_t::sprites));

			state.SetObjectColor(finalcol);
			state.SetAddColor(cursec->AdditiveColors[sector_t::sprites] | 0xff000000);
		}
		SetColor(state, di->Level, di->lightmode, lightlevel, rel, di->isFullbrightScene(), Colormap, trans);
	}


	if (Colormap.FadeColor.isBlack()) foglevel = lightlevel;

	if (RenderStyle.Flags & STYLEF_FadeToBlack)
	{
		Colormap.FadeColor = 0;
		additivefog = true;
	}

	if (RenderStyle.BlendOp == STYLEOP_RevSub || RenderStyle.BlendOp == STYLEOP_Sub)
	{
		if (!modelframe)
		{
			// non-black fog with subtractive style needs special treatment
			if (!Colormap.FadeColor.isBlack())
			{
				foglayer = true;
				// Due to the two-layer approach we need to force an alpha test that lets everything pass
				state.AlphaFunc(Alpha_Greater, 0);
			}
		}
		else RenderStyle.BlendOp = STYLEOP_Fuzz;	// subtractive with models is not going to work.
	}

	if (!foglayer) SetFog(state, di->Level, di->lightmode, foglevel, rel, di->isFullbrightScene(), &Colormap, additivefog);
	else
	{
		state.EnableFog(false);
		state.SetFog(0, 0);
	}

	int clampmode = CLAMP_XY;

	if (texture && texture->isNoMipmap())
	{
		clampmode = CLAMP_XY_NOMIP;
	}

	uint32_t spritetype = actor? uint32_t(actor->renderflags & RF_SPRITETYPEMASK) : 0;
	if (texture && spritetype == RF_FLATSPRITE && texture->GetShaderIndex() >= FIRST_USER_SHADER)
	{
		extern void HC_BindDecalMaterial(FRenderState &, FGameTexture *, int, FTranslationID, int, PalEntry);
		const PalEntry surfaceColor = IsWallHoleOverlay(texture) ? PalEntry(actor->fillcolor) : PalEntry(0u);
		HC_BindDecalMaterial(state, texture, clampmode, translation, OverrideShader, surfaceColor);
	}
	else if (texture) state.SetMaterial(texture, UF_Sprite, CTF_ActorScale | ((spritetype == RF_FACESPRITE) ? CTF_Expand : 0), clampmode, translation, OverrideShader);
	else if (!modelframe) state.EnableTexture(false);

	//SetColor(lightlevel, rel, Colormap, trans);

	unsigned int iter = lightlist ? lightlist->Size() : 1;
	bool clipping = false;
	if (lightlist || topclip != LARGE_VALUE || bottomclip != -LARGE_VALUE)
	{
		clipping = true;
		state.EnableSplit(true);
	}

	secplane_t bottomp = { { 0, 0, -1. }, bottomclip, 1. };
	secplane_t topp = { { 0, 0, -1. }, topclip, 1. };
	for (unsigned i = 0; i < iter; i++)
	{
		if (lightlist)
		{
			// set up the light slice
			secplane_t *topplane = i == 0 ? &topp : &(*lightlist)[i].plane;
			secplane_t *lowplane = i == (*lightlist).Size() - 1 ? &bottomp : &(*lightlist)[i + 1].plane;
			int thislight = (*lightlist)[i].caster != nullptr ? RescaleLightLevel(*(*lightlist)[i].p_lightlevel) : lightlevel;
			int thisll = actor == nullptr ? thislight : (uint8_t)actor->Sector->CheckSpriteGlow(thislight, actor->InterpolatedPosition(vp.TicFrac));

			FColormap thiscm;
			thiscm.CopyFog(Colormap);
			CopyFrom3DLight(thiscm, &(*lightlist)[i]);
			if (di->Level->flags3 & LEVEL3_NOCOLOREDSPRITELIGHTING)
			{
				thiscm.Decolorize();
			}

			SetColor(state, di->Level, di->lightmode, thisll, rel, di->isFullbrightScene(), thiscm, trans);
			if (!foglayer)
			{
				SetFog(state, di->Level, di->lightmode, thislight, rel, di->isFullbrightScene(), &thiscm, additivefog);
			}
			SetSplitPlanes(state, *topplane, *lowplane);
		}
		else if (clipping)
		{
			SetSplitPlanes(state, topp, bottomp);
		}

		if (!modelframe)
		{
			state.SetNormal(0, 0, 0);


			if (screen->BuffersArePersistent())
			{
				CreateVertices(di);
			}
			if (polyoffset)
			{
				state.SetDepthBias(-1, -128);
			}
			state.SetLightIndex(-1);
			if (surfaceDecalVertices > 0)
				state.Draw(DT_Triangles, vertexindex, surfaceDecalVertices);
			else if (surfaceDecalVertices < 0)
				state.Draw(DT_TriangleStrip, vertexindex, HC_SpriteVerts(this));

			if (foglayer)
			{
				// If we get here we know that we have colored fog and no fixed colormap.
				SetFog(state, di->Level, di->lightmode, foglevel, rel, false, &Colormap, additivefog);
				state.SetTextureMode(TM_FOGLAYER);
				state.SetRenderStyle(STYLE_Translucent);
				if (surfaceDecalVertices > 0)
					state.Draw(DT_Triangles, vertexindex, surfaceDecalVertices);
				else if (surfaceDecalVertices < 0)
					state.Draw(DT_TriangleStrip, vertexindex, HC_SpriteVerts(this));
				state.SetTextureMode(TM_NORMAL);
			}
		}
		else
		{
			if (actor && di->Level->LightProbes.Size() > 0)
			{
				LightProbe* probe = FindLightProbe(di->Level, actor->X(), actor->Y(), actor->Center());
				if (probe)
					state.SetDynLight(probe->Red, probe->Green, probe->Blue);
			}

			if(actor && (actor->flags9 & MF9_DECOUPLEDANIMATIONS))
			{
				IFVIRTUALPTR(actor, AActor, AnimateBones)
				{
					CallVM<void>(func, actor, di->Viewpoint.TicFrac);
				}
			}

			ModelShadowRenderer renderer(di, state, index == -1 ? -1 : dynlightindex);
			float savedClip[2];
			if (index == -1 && actor)	// HEADoom flattened model shadow: the model squashed onto its floor along the shadow, flat black
			{
				int wall = -1;
				const float cut = HC_ShadowClip(actor->Level, x, y, z, shadowDX * shadowLen, shadowDY * shadowLen, false, &wall);
				const float fz = z, gz = fz + 0.5f;
				const float height = max((float)actor->Height, 1.f);
				float k = shadowLen * cut / height;
				if (cut < 1 && wall >= 0 && hc_shadows_walls && !(screen->hwcaps & RFL_NO_CLIP_PLANES))
				{
					const auto &line = actor->Level->lines[wall];
					const auto delta = line.Delta();
					const double wallLength = delta.Length();
					float nx = float(delta.Y / wallLength), ny = float(-delta.X / wallLength);
					float incidence = nx * shadowDX + ny * shadowDY;
					if (incidence < 0)
					{
						nx = -nx; ny = -ny; incidence = -incidence;
					}
					// Put the crease half a unit into the room so both passes meet clear of the wall.
					const float plane = float(nx * line.v1->fX() + ny * line.v1->fY()) - 0.5f;
					// Fold only when the shadow's width lands on this wall (or a wall in line with it): past a line's end
					// the fold plane goes on in the air. Rays from both sides of the thing must hit the same plane.
					const float r = max((float)actor->radius, 8.f), sx = -shadowDY * r, sy = shadowDX * r;
					bool fits = true;
					for (int sd = -1; sd <= 1 && fits; sd += 2)
					{
						int w2 = -1;
						const float c2 = HC_ShadowClip(actor->Level, x + sd * sx, y + sd * sy, z, shadowDX * shadowLen, shadowDY * shadowLen, false, &w2);
						if (w2 < 0 || c2 >= 1) fits = false;
						else if (w2 != wall)
						{
							const auto &l2 = actor->Level->lines[w2];
							const auto d2 = l2.Delta();
							const double L2 = max(d2.Length(), 1e-3);
							fits = fabs(d2.Y / L2 * nx - d2.X / L2 * ny) > 0.99 && fabsf(float(nx * l2.v1->fX() + ny * l2.v1->fY()) - 0.5f - plane) < 2.f;
						}
					}
					if (fits && incidence > 1e-4f)
					{
						k = shadowLen / height;
						const float kw = max(k, 0.05f);
						const float px = shadowDX / incidence, py = shadowDY / incidence;
						const float h = (-plane) / incidence;
						// Along the shadow ray, distance e past the crease goes up the wall as e / k: the light ray drops one
						// unit per k units, so a point at height t ends at t minus its drop to the wall, never above t.
						const float wallMatrix[16] = {
							1 - px * nx, nx / (incidence * kw), -py * nx, 0,
							0, 1, 0, 0,
							-px * ny, ny / (incidence * kw), 1 - py * ny, 0,
							-shadowDX * h, gz + h / kw - fz, -shadowDY * h, 1
						};
						renderer.wall.loadMatrix(wallMatrix);
						renderer.floorTop = { -nx, -ny, 1, gz + plane };
						renderer.wallBottom = { 0, 0, 1, gz };

						const bool back = P_PointOnLineSidePrecise(x, y, &line);
						const auto *nearSector = back ? line.backsector : line.frontsector;
						const auto *farSector = back ? line.frontsector : line.backsector;
						const secplane_t *cap = nearSector ? &nearSector->ceilingplane : &topp;
						const DVector2 hit(x + shadowDX * shadowLen * cut, y + shadowDY * shadowLen * cut);
						if (farSector)
						{
							const double floor = farSector->floorplane.ZatPoint(hit);
							if (farSector->ceilingplane.ZatPoint(hit) - floor >= 1 && floor < cap->ZatPoint(hit))
								cap = &farSector->floorplane;
						}
						const auto &normal = cap->Normal();
						renderer.wallTop = { float(normal.X), float(normal.Y), float(cap->negiC), float(cap->fD()) };

						renderer.fold = true;
						state.GetClipSplit(savedClip);
						state.SetClipSplit(max(savedClip[0], bottomclip), min(savedClip[1], topclip));
						state.EnableSplit(true);
					}
				}
				const float ax = shadowDX * k, az = shadowDY * k;
				const float mtx[16] = { 1, 0, 0, 0,  ax, 0, az, 0,  0, 0, 1, 0,  -ax * fz, gz, -az * fz, 1 };
				renderer.hcShadow = true;
				renderer.hcFlat.loadMatrix(mtx);
				state.SetRenderStyle(STYLE_Translucent);
				state.SetTextureMode(TM_NORMAL);
				state.EnableTexture(false);
				state.SetDynLight(0, 0, 0);
				state.SetAddColor(0);
				state.SetColor(0, 0, 0, trans);
			}
			RenderModel(&renderer, x, y, z, modelframe, actor, Net_ModifyObjectFrac(actor, di->Viewpoint.TicFrac));
			if (renderer.fold)
			{
				state.SetClipSplit(savedClip);
				state.EnableSplit(false);
			}
			if (renderer.hcShadow) state.EnableTexture(true);
			state.SetVertexBuffer(screen->mVertexData);
		}
	}

	if (clipping)
	{
		state.EnableSplit(false);
	}

	if (translucent)
	{
		state.EnableBrightmap(true);
		state.SetRenderStyle(STYLE_Translucent);
		state.SetTextureMode(TM_NORMAL);
		if (actor != nullptr && (actor->renderflags & RF_SPRITETYPEMASK) == RF_FLATSPRITE)
		{
			state.ClearDepthBias();
		}
	}
	else if (modelframe == nullptr)
	{
		state.ClearDepthBias();
	}

	state.SetObjectColor(0xffffffff);
	state.SetAddColor(0);
	state.EnableTexture(true);
	state.SetDynLight(0, 0, 0);
}

//==========================================================================
//
//
//
//==========================================================================

void HandleSpriteOffsets(Matrix3x4 *mat, const FRotator *HW, FVector2 *offset, bool XYBillboard)
{
	FAngle zero = FAngle::fromDeg(0);
	FAngle pitch = (XYBillboard) ? HW->Pitch : zero;
	FAngle yaw = FAngle::fromDeg(270.) - HW->Yaw;

	FQuaternion quat = FQuaternion::FromAngles(yaw, pitch, zero);
	FVector3 sideVec = quat * FVector3(0, 1, 0);
	FVector3 upVec = quat * FVector3(0, 0, 1);
	FVector3 res = sideVec * offset->X + upVec * offset->Y;
	mat->Translate(res.X, res.Z, res.Y);
}

bool HWSprite::CalculateVertices(HWDrawInfo* di, FVector3* v, DVector3* vp)
{
	float pixelstretch = di->Level->pixelstretch;

	FVector3 center = FVector3((x1 + x2) * 0.5, (y1 + y2) * 0.5, (z1 + z2) * 0.5);
	const auto& HWAngles = di->Viewpoint.HWAngles;
	Matrix3x4 mat;
	if (actor != nullptr && (actor->renderflags & RF_SPRITETYPEMASK) == RF_FLATSPRITE)
	{
		// [MC] Rotate around the center or offsets given to the sprites.
		// Counteract any existing rotations, then rotate the angle.
		// Tilt the actor up or down based on pitch (increase 'somersaults' forward).
		// Then counteract the roll and DO A BARREL ROLL.

		mat.MakeIdentity();
		FAngle pitch = FAngle::fromDeg(-Angles.Pitch.Degrees());
		pitch.Normalized180();

		mat.Translate(x, z, y);
		mat.Rotate(0, 1, 0, 270. - Angles.Yaw.Degrees());
		mat.Rotate(1, 0, 0, pitch.Degrees());

		if (actor->renderflags & RF_ROLLCENTER)
		{
			mat.Translate(center.X - x, 0, center.Y - y);
			mat.Rotate(0, 1, 0, - Angles.Roll.Degrees());
			mat.Translate(-center.X, -z, -center.Y);
		}
		else
		{
			mat.Rotate(0, 1, 0, - Angles.Roll.Degrees());
			mat.Translate(-x, -z, -y);
		}
		v[0] = mat * FVector3(x2, z, y2);
		v[1] = mat * FVector3(x1, z, y2);
		v[2] = mat * FVector3(x2, z, y1);
		v[3] = mat * FVector3(x1, z, y1);

		return true;
	}

	// [DVR] +ANGLEDROLL
	const bool AngledRoll = (actor != nullptr && actor->renderflags2 & RF2_ANGLEDROLL);

	// [BB] Billboard stuff
	const bool drawWithXYBillboard = ((particle && (gl_billboard_particles || gl_billboard_mode == 1) && !(particle->flags & SPF_NO_XY_BILLBOARD))
		|| (actor && !(actor->renderflags & RF_FORCEYBILLBOARD) && (gl_billboard_mode == 1 || actor->renderflags & RF_FORCEXYBILLBOARD))) && !AngledRoll;

	bool drawBillboardFacingCamera = gl_billboard_faces_camera;
	if (!hw_force_cambbpref)
	{
		if (actor)
		{
			if (actor->renderflags2 & RF2_BILLBOARDNOFACECAMERA)
				drawBillboardFacingCamera = false;
			else if (actor->renderflags2 & RF2_BILLBOARDFACECAMERA)
				drawBillboardFacingCamera = true;
		}
		else if (particle && particle->texture.isValid())
		{
			if (particle->flags & SPF_NOFACECAMERA)
				drawBillboardFacingCamera = false;
			else if (particle->flags & SPF_FACECAMERA)
				drawBillboardFacingCamera = true;
		}
	}

	// [Nash] has +ROLLSPRITE
	const bool drawRollSpriteActor = (actor != nullptr && actor->renderflags & RF_ROLLSPRITE);
	const bool drawRollParticle = (particle != nullptr && particle->flags & SPF_ROLL);
	const bool doRoll = (drawRollSpriteActor || drawRollParticle);

	// [fgsfds] check sprite type mask
	uint32_t spritetype = (uint32_t)-1;
	if (actor != nullptr) spritetype = actor->renderflags & RF_SPRITETYPEMASK;

	// [Nash] is a flat sprite
	const bool isWallSprite = (actor != nullptr) && (spritetype == RF_WALLSPRITE);
	const bool useOffsets = ((actor != nullptr) && !(actor->renderflags & RF_ROLLCENTER)) || (particle && !(particle->flags & SPF_ROLLCENTER));

	FVector2 offset = FVector2( offx, offy );
	float xx = -center.X + x;
	float yy = -center.Y + y;
	float zz = -center.Z + z;
	// [Nash] check for special sprite drawing modes
	if (drawWithXYBillboard || drawBillboardFacingCamera || isWallSprite)
	{
		mat.MakeIdentity();
		mat.Translate(center.X, center.Z, center.Y); // move to sprite center
		mat.Scale(1.0, 1.0/pixelstretch, 1.0);	// unstretch sprite by level aspect ratio

		// [MC] Sprite offsets.
		if (!offset.isZero())
			HandleSpriteOffsets(&mat, &HWAngles, &offset, true);

		// Order of rotations matters. Perform yaw rotation (Y, face camera) before pitch (X, tilt up/down).
		if (drawBillboardFacingCamera && !isWallSprite)
		{
			// [CMB] Rotate relative to camera XY position, not just camera direction,
			// which is nicer in VR
			float xrel = center.X - vp->X;
			float yrel = center.Y - vp->Y;
			float absAngleDeg = atan2(-yrel, xrel) * (180 / M_PI);
			float counterRotationDeg = 270. - HWAngles.Yaw.Degrees(); // counteracts existing sprite rotation
			float relAngleDeg = counterRotationDeg + absAngleDeg;

			mat.Rotate(0, 1, 0, relAngleDeg);
		}

		// [fgsfds] calculate yaw vectors
		float rollDegrees = doRoll ? Angles.Roll.Degrees() : 0;
		float angleRad = (FAngle::fromDeg(270.) - HWAngles.Yaw).Radians();

		// [fgsfds] Rotate the sprite about the sight vector (roll)
		if (isWallSprite)
		{
			float yawvecX = Angles.Yaw.Cos();
			float yawvecY = Angles.Yaw.Sin();
			mat.Rotate(0, 1, 0, 0);
			if (drawRollSpriteActor)
			{

				if (useOffsets) mat.Translate(xx, zz, yy);
				mat.Rotate(yawvecX, 0, yawvecY, rollDegrees);
				if (useOffsets) mat.Translate(-xx, -zz, -yy);
			}
		}
		else if (doRoll)
		{
			if (useOffsets) mat.Translate(xx, zz, yy);
			if (drawWithXYBillboard)
			{
				mat.Rotate(-sin(angleRad), 0, cos(angleRad), -HWAngles.Pitch.Degrees());
			}
			mat.Rotate(cos(angleRad), 0, sin(angleRad), rollDegrees);
			if (useOffsets) mat.Translate(-xx, -zz, -yy);
		}
		else if (drawWithXYBillboard)
		{
			// Rotate the sprite about the vector starting at the center of the sprite
			// triangle strip and with direction orthogonal to where the player is looking
			// in the x/y plane.
			mat.Rotate(-sin(angleRad), 0, cos(angleRad), -HWAngles.Pitch.Degrees());
		}

		mat.Scale(1.0, pixelstretch, 1.0);	// stretch sprite by level aspect ratio
		mat.Translate(-center.X, -center.Z, -center.Y); // retreat from sprite center

		v[0] = mat * FVector3(x1, z1, y1);
		v[1] = mat * FVector3(x2, z1, y2);
		v[2] = mat * FVector3(x1, z2, y1);
		v[3] = mat * FVector3(x2, z2, y2);
	}
	else // traditional "Y" billboard mode
	{
		if (doRoll || !offset.isZero() || (actor && (actor->renderflags2 & RF2_ISOMETRICSPRITES)))
		{
			mat.MakeIdentity();

			if (!offset.isZero())
				HandleSpriteOffsets(&mat, &HWAngles, &offset, false);

			if (doRoll)
			{
				// Compute center of sprite
				float angleRad = (FAngle::fromDeg(270.) - HWAngles.Yaw).Radians();
				float rollDegrees = Angles.Roll.Degrees();
				float pitchDegrees = 0.0;

				if (AngledRoll)
				{
					rollDegrees = fmodf(rollDegrees, 360.0f);
					DAngle ang = di->Viewpoint.Angles.Yaw + actor->Angles.Yaw + actor->AngledRollOffset - DAngle::fromDeg(90.0);
					angleRad = ang.Radians();
					FVector3 relPos = center - FVector3(di->Viewpoint.Pos);
					if (useOffsets) relPos += FVector3(xx, yy, zz);

					Matrix3x4 rolltilt;
					rolltilt.MakeIdentity();
					ang = actor->Angles.Yaw + actor->AngledRollOffset;
					rolltilt.Rotate(ang.Cos(), ang.Sin(), 0.0, -rollDegrees);
					pitchDegrees = 270.0 - DVector3(rolltilt * relPos).Angle().Degrees();
				}

				mat.Translate(center.X, center.Z, center.Y);
				if (useOffsets) mat.Translate(xx, zz, yy);
				mat.Scale(1.0, 1.0/pixelstretch, 1.0);	// unstretch sprite by level aspect ratio
				if (AngledRoll) mat.Rotate(0.0, 1.0, 0.0, -HWAngles.Yaw.Degrees()); // Cancel regular Y-billboarding
				mat.Rotate(cos(angleRad), 0, sin(angleRad), rollDegrees);
				if (AngledRoll) mat.Rotate(0.0, 1.0, 0.0, pitchDegrees); // New Y-billboarding about rolled z-axis
				mat.Scale(1.0, pixelstretch, 1.0);	// stretch sprite by level aspect ratio
				if (useOffsets) mat.Translate(-xx, -zz, -yy);
				mat.Translate(-center.X, -center.Z, -center.Y);
			}

			if (actor && (actor->renderflags2 & RF2_ISOMETRICSPRITES) && di->Viewpoint.bDoOrtho)
			{
				float angleRad = (FAngle::fromDeg(270.) - HWAngles.Yaw).Radians();
				mat.Translate(center.X, center.Z, center.Y);
				mat.Translate(0.0, z2 - center.Z, 0.0);
				mat.Rotate(-sin(angleRad), 0, cos(angleRad), -actor->isotheta);
				mat.Translate(0.0, center.Z - z2, 0.0);
				mat.Translate(-center.X, -center.Z, -center.Y);
			}

			v[0] = mat * FVector3(x1, z1, y1);
			v[1] = mat * FVector3(x2, z1, y2);
			v[2] = mat * FVector3(x1, z2, y1);
			v[3] = mat * FVector3(x2, z2, y2);

		}
		else
		{
			v[0] = FVector3(x1, z1, y1);
			v[1] = FVector3(x2, z1, y2);
			v[2] = FVector3(x1, z2, y1);
			v[3] = FVector3(x2, z2, y2);
		}

	}
	return false;
}

//==========================================================================
//
//
//
//==========================================================================

inline void HWSprite::PutSprite(HWDrawInfo *di, bool translucent)
{
	// That's a lot of checks...
	if (modelframe && !modelframe->isVoxel && !(modelframeflags & MDL_NOPERPIXELLIGHTING) && RenderStyle.BlendOp != STYLEOP_Shadow
		&& gl_light_sprites && di->Level->HasDynamicLights && !di->isFullbrightScene() && !fullbright
		&& actor && !(actor->ObjectFlags & OF_ClientSide) && !(actor->renderflags2 & RF2_NODYNAMICLIGHTING) && index >= 0)	// HEADoom: flattened model shadows need no lights
	{
		hw_GetDynModelLight(actor, lightdata);
		dynlightindex = screen->mLights->UploadLights(lightdata);
	}
	else
		dynlightindex = -1;

	vertexindex = -1;
	if (!screen->BuffersArePersistent())
	{
		CreateVertices(di);
	}
	di->AddSprite(this, translucent);
}

//==========================================================================
//
//
//
//==========================================================================

namespace
{
struct SurfaceDecalVertex
{
	DVector2 pos;
	DVector2 uv;
};

using SurfaceDecalPolygon = TArray<SurfaceDecalVertex>;

template<class Distance>
void ClipSurfaceDecal(SurfaceDecalPolygon &polygon, SurfaceDecalPolygon &scratch, Distance distance)
{
	if (polygon.Size() < 3) return;
	scratch.Clear();
	auto prev = polygon.Last();
	double prevDistance = distance(prev.pos);
	for (const auto &vertex : polygon)
	{
		const double d = distance(vertex.pos);
		if ((d < 0) != (prevDistance < 0))
		{
			const double t = prevDistance / (prevDistance - d);
			scratch.Push({prev.pos + (vertex.pos - prev.pos) * t, prev.uv + (vertex.uv - prev.uv) * t});
		}
		if (d >= 0) scratch.Push(vertex);
		prev = vertex;
		prevDistance = d;
	}
	polygon.Swap(scratch);
}

double DecalCross(const DVector2 &a, const DVector2 &b)
{
	return a.X * b.Y - a.Y * b.X;
}

void CreateSurfaceDecalVertices(HWSprite &sprite, const FVector3 (&quad)[4], const sector_t &sector)
{
	const auto *actor = sprite.actor;
	const bool ceiling = actor->args[1] < 0;
	const secplane_t *plane = ceiling ? &sector.ceilingplane : &sector.floorplane;
	const int support = actor->args[2] - 1;
	sprite.surfaceDecalVertices = 0;
	if (support >= 0)
	{
		plane = nullptr;
		double nearest = 0.;
		for (const auto *floor : sector.e->XFloor.ffloors)
		{
			if (!floor->master || floor->master->Index() != support || !(floor->flags & FF_EXISTS)) continue;
			const auto *candidate = ceiling ? floor->bottom.plane : floor->top.plane;
			const double distance = fabs(candidate->ZatPoint(actor) - actor->Z());
			if (!plane || distance < nearest)
			{
				plane = candidate;
				nearest = distance;
			}
		}
		if (!plane) return;
	}

	const DVector2 shift(actor->args[3] / 65536., actor->args[4] / 65536.);
	const SurfaceDecalVertex corners[] = {
		{ DVector2(quad[0].X, quad[0].Z) + shift, {sprite.ul, sprite.vt} },
		{ DVector2(quad[1].X, quad[1].Z) + shift, {sprite.ur, sprite.vt} },
		{ DVector2(quad[3].X, quad[3].Z) + shift, {sprite.ur, sprite.vb} },
		{ DVector2(quad[2].X, quad[2].Z) + shift, {sprite.ul, sprite.vb} },
	};
	double left = corners[0].pos.X, right = left, bottom = corners[0].pos.Y, top = bottom;
	for (const auto &v : corners)
	{
		left = min(left, v.pos.X);
		right = max(right, v.pos.X);
		bottom = min(bottom, v.pos.Y);
		top = max(top, v.pos.Y);
	}

	// Reuse the clipping work buffers for successive marks on the render thread.
	thread_local SurfaceDecalPolygon polygon, scratch;
	thread_local TArray<FFlatVertex> vertices;
	vertices.Clear();
	const double bias = 0.0625 / fabs(plane->Normal().Z) * (ceiling ? -1 : 1);
	auto addVertex = [&](const SurfaceDecalVertex &v)
	{
		FFlatVertex vert;
		vert.Set(float(v.pos.X), float(plane->ZatPoint(v.pos) + bias), float(v.pos.Y), float(v.uv.X), float(v.uv.Y));
		vertices.Push(vert);
	};
	auto clipToLeaf = [&](unsigned count, auto point)
	{
		const auto origin = point(0);
		double area = 0;
		for (unsigned i = 1; i + 1 < count; ++i)
			area += DecalCross(point(i) - origin, point(i + 1) - origin);
		if (area == 0) return;
		const double sign = area > 0 ? 1 : -1;
		polygon.Clear();
		for (const auto &corner : corners) polygon.Push(corner);
		for (unsigned i = 0; i < count && polygon.Size() >= 3; ++i)
		{
			const auto p = point(i);
			const auto edge = point((i + 1) % count) - p;
			ClipSurfaceDecal(polygon, scratch, [&](const DVector2 &v) { return sign * DecalCross(edge, v - p); });
		}
		if (support >= 0)
		{
			// A sloped 3D floor may intersect the host sector's floor or ceiling within a leaf.
			ClipSurfaceDecal(polygon, scratch, [&](const DVector2 &v) { return plane->ZatPoint(v) - sector.floorplane.ZatPoint(v); });
			ClipSurfaceDecal(polygon, scratch, [&](const DVector2 &v) { return sector.ceilingplane.ZatPoint(v) - plane->ZatPoint(v); });
		}
		for (unsigned i = 1; i + 1 < polygon.Size(); ++i)
		{
			addVertex(polygon[0]);
			addVertex(polygon[i]);
			addVertex(polygon[i + 1]);
		}
	};

	for (int i = 0; i < sector.subsectorcount; ++i)
	{
		const auto *leaf = sector.subsectors[i];
		if (leaf->numlines < 3 || left > leaf->bbox.Right() || right < leaf->bbox.Left() ||
			bottom > leaf->bbox.Top() || top < leaf->bbox.Bottom()) continue;
		auto point = [&](unsigned j)
		{
			const auto *v = leaf->firstline[j].v1;
			return DVector2(v->fX(), v->fY());
		};
		if ((leaf->flags & SSECF_HOLE) && leaf->numlines > 3)
		{
			// Match the floor mesh's triangulation for non-convex hole fillers.
			std::vector<std::vector<std::pair<double, double>>> ring(1);
			for (unsigned j = 0; j < leaf->numlines; ++j)
			{
				const auto v = point(j);
				ring[0].emplace_back(v.X, v.Y);
			}
			const auto indices = mapbox::earcut(ring);
			for (size_t j = 0; j < indices.size(); j += 3)
				clipToLeaf(3, [&](unsigned k) { return point(indices[j + k]); });
		}
		else clipToLeaf(leaf->numlines, point);
	}

	if (vertices.Size())
	{
		const auto allocation = screen->mVertexData->AllocVertices(vertices.Size());
		std::copy(vertices.begin(), vertices.end(), allocation.first);
		sprite.vertexindex = allocation.second;
		sprite.surfaceDecalVertices = vertices.Size();
	}
}
}

void HWSprite::CreateVertices(HWDrawInfo *di)
{
	if (modelframe == nullptr)
	{
		FVector3 v[4];
		polyoffset = CalculateVertices(di, v, &di->Viewpoint.Pos);
		static const FName surfaceDecalClass("HC_PenDecal");
		if (actor && polyoffset && actor->args[0] > 0 && actor->IsKindOf(surfaceDecalClass))
		{
			const unsigned sectorIndex = unsigned(actor->args[0] - 1);
			if (sectorIndex < di->Level->sectors.Size())
			{
				CreateSurfaceDecalVertices(*this, v, di->Level->sectors[sectorIndex]);
				return;
			}
		}
		float cvt = vt, cvb = vb, cul[2] = { ul, ul }, cur[2] = { ur, ur };	// shadow cuts (HC_ShadowClip)
		const int nv = HC_SpriteVerts(this);
		FVector3 top[2];	// B13 wall part: top left/right; fV/tV: texture v at the fold and at the top
		float fV[2], tV[2];
		// HEADoom fake-light glows float 0.5 over their floor (GAP, fakelights.zc), enough to win the depth test. The flat
		// sprite depth bias pulled them in front of what stands on the floor (a car's tires seen from low).
		if (polyoffset && actor && actor->IsKindOf(NAME_HC_FakeLight)) polyoffset = false;
		if (shadowK > 0)	// HEADoom light shadows: feet stay at the base, head points away from the light
		{
			float fx = (x1 + x2) * 0.5f, fy = (y1 + y2) * 0.5f;
			const float hw = sqrtf((x2 - x1) * (x2 - x1) + (y2 - y1) * (y2 - y1)) * 0.5f;
			if (shadowLen > 0 && actor && actor->Z() > z + 1)	// in the air: the shadow slides away from the light like the ray from its feet would
			{
				const float lift = float(actor->Z() - z) * shadowLen / max((v[0][1] - v[2][1]) / 0.15f, 1.f);
				fx += shadowDX * lift; fy += shadowDY * lift;
			}
			float px = -shadowDY, py = shadowDX;
			if (px * (x2 - x1) + py * (y2 - y1) < 0) { px = -px; py = -py; }	// keep left/right as seen, no mirroring
			int wl = -1;
			const float cut = shadowLen > 0 && actor ? HC_ShadowClip(actor->Level, fx, fy, z, shadowDX * shadowLen, shadowDY * shadowLen, false, &wl) : 1.f;
			const float gz = z + 0.5f, tx = shadowDX * shadowLen * cut, ty = shadowDY * shadowLen * cut;
			const float H = max((v[0][1] - v[2][1]) / 0.15f, 1.f);	// sprite height (a shadow sprite comes squashed to 0.15, Process)
			cvt = vb + (vt - vb) * cut;	// cut shadow: only the part of the sprite up to the cut
			const FVector3 g[4] = {
				FVector3(fx - px * hw + tx, gz, fy - py * hw + ty), FVector3(fx + px * hw + tx, gz, fy + py * hw + ty),
				FVector3(fx - px * hw, gz, fy - py * hw), FVector3(fx + px * hw, gz, fy + py * hw) };
			for (int i = 0; i < 4; i++) v[i] += (g[i] - v[i]) * shadowK;
			for (int s = 0; s < 2; s++) { top[s] = v[s]; fV[s] = tV[s] = cvt; }
			if (nv == 6 && wl >= 0 && hc_shadows_walls && shadowK >= 1)
			{
				// B13: the shadow stands up the wall it was cut at. Each side meets the wall line on its own (slanted walls);
				// a point f along the shadow (0 feet, 1 tip) past the wall at t sits (f - t) * H up it, up to the wall's top
				// (a step's top, the ceiling). 0.5 off the wall, like the floor part off the floor.
				// shortcut: a side whose ray misses the line keeps the flat cut; a shadow taller than a step ends at its top.
				const line_t *ld = &actor->Level->lines[wl];
				const float Lx = (float)ld->v1->fX(), Ly = (float)ld->v1->fY(), Ldx = (float)ld->Delta().X, Ldy = (float)ld->Delta().Y;
				const float Dx = shadowDX * shadowLen, Dy = shadowDY * shadowLen, den = Dx * Ldy - Dy * Ldx;
				float nx = Ldy, ny = -Ldx;	// wall normal toward the thing
				if (nx * Dx + ny * Dy > 0) { nx = -nx; ny = -ny; }
				const float nl = 0.5f / max(sqrtf(nx * nx + ny * ny), 1e-3f); nx *= nl; ny *= nl;
				const bool back = P_PointOnLineSidePrecise(fx, fy, ld);
				const sector_t *nearS = back ? ld->backsector : ld->frontsector, *farS = back ? ld->frontsector : ld->backsector;
				for (int s = 0; s < 2 && fabsf(den) > 1e-4f; s++)
				{
					const float sx = fx + (s ? px : -px) * hw, sy = fy + (s ? py : -py) * hw;
					const float t = ((Lx - sx) * Ldy - (Ly - sy) * Ldx) / den, u = ((Lx - sx) * Dy - (Ly - sy) * Dx) / den;
					const float um = (2.f * hw + 4.f) / max(sqrtf(Ldx * Ldx + Ldy * Ldy), 1.f);	// a wall built of short lines: allow the shadow's width past this one
					if (t <= 0 || t >= 1 || u < -um || u > 1.f + um) continue;
					const DVector2 ip(sx + Dx * t, sy + Dy * t);
					float wt = nearS ? (float)nearS->ceilingplane.ZatPoint(ip) : gz;
					if (farS)
					{
						const float ff = (float)farS->floorplane.ZatPoint(ip), fc = (float)farS->ceilingplane.ZatPoint(ip);
						if (fc - ff >= 1) wt = min(wt, ff);	// open past it: a step, up to its top
					}
					const float w = clamp(min((1 - t) * H, wt - gz), 0.f, H);
					v[s] = FVector3(float(ip.X) + nx, gz, float(ip.Y) + ny);
					top[s] = FVector3(v[s][0], gz + w, v[s][2]);
					fV[s] = vb + (vt - vb) * t;
					tV[s] = vb + (vt - vb) * (t + w / H);
				}
			}
			if (shadowLen < 0)	// blob (3D model): flat square of half-size -shadowLen centered on the thing
			{
				// each side cut at a ledge or wall like the long shadows (a blob wider than a desk hung past its edge)
				const float r = -shadowLen;
				auto Lv = actor ? actor->Level : nullptr;
				const float cl = Lv ? HC_ShadowClip(Lv, x, y, z, -r, 0) : 1.f, cr = Lv ? HC_ShadowClip(Lv, x, y, z, r, 0) : 1.f;
				const float cu = Lv ? HC_ShadowClip(Lv, x, y, z, 0, r) : 1.f, cd = Lv ? HC_ShadowClip(Lv, x, y, z, 0, -r) : 1.f;
				v[0] = FVector3(x - r * cl, gz, y + r * cu); v[1] = FVector3(x + r * cr, gz, y + r * cu);
				v[2] = FVector3(x - r * cl, gz, y - r * cd); v[3] = FVector3(x + r * cr, gz, y - r * cd);
				// For blobs, shadowDX/DY are the supporting plane gradients.
				for (auto &vertex : v)
					vertex[1] += (vertex[0] - x) * shadowDX + (vertex[2] - y) * shadowDY;
				const float ul0 = ul + (ur - ul) * (1 - cl) * 0.5f, ur0 = ul + (ur - ul) * (1 + cr) * 0.5f;
				cul[0] = cul[1] = ul0; cur[0] = cur[1] = ur0;
				cvt = vb + (vt - vb) * (1 + cu) * 0.5f; cvb = vb + (vt - vb) * (1 - cd) * 0.5f;
			}
		}
		auto vert = screen->mVertexData->AllocVertices(nv);
		auto vp = vert.first;
		vertexindex = vert.second;

		float U[4] = { cul[0], cur[0], cul[1], cur[1] }, V[4] = { cvt, cvt, cvb, cvb };
		if (shadowK <= 0 && actor && actor->args[4] == 1 && actor->IsKindOf(NAME_HC_FakeLight))
		{
			// HEADoom fake-light glow cut at walls/ledges (fakelights.zc AxisCut, measured once at load): each side of the
			// axis-aligned quad pulled in to its cut, the texture with it, so the glow stays where the light is
			const float c[4] = { actor->args[0] * 0.001f, actor->args[1] * 0.001f, actor->args[2] * 0.001f, actor->args[3] * 0.001f };	// -x, +x, -y, +y
			const float cx = (v[0][0] + v[1][0] + v[2][0] + v[3][0]) * 0.25f, cy = (v[0][2] + v[1][2] + v[2][2] + v[3][2]) * 0.25f;
			const float uc = (ul + ur) * 0.5f, vc = (vt + vb) * 0.5f;
			const bool uIsX = fabsf(v[1][0] - v[0][0]) >= fabsf(v[1][2] - v[0][2]);
			for (int i = 0; i < 4; i++)
			{
				const float dx = v[i][0] - cx, dy = v[i][2] - cy, fx = c[dx < 0 ? 0 : 1], fy = c[dy < 0 ? 2 : 3];
				v[i][0] = cx + dx * fx; v[i][2] = cy + dy * fy;
				U[i] = uc + (U[i] - uc) * (uIsX ? fx : fy); V[i] = vc + (V[i] - vc) * (uIsX ? fy : fx);
			}
		}
		if (nv == 6)	// strip: wall top L/R, fold L/R, feet L/R (wall part degenerate when not folded)
		{
			vp[0].Set(top[0][0], top[0][1], top[0][2], U[0], tV[0]);
			vp[1].Set(top[1][0], top[1][1], top[1][2], U[1], tV[1]);
			V[0] = fV[0]; V[1] = fV[1];
			vp += 2;
		}
		for (int i = 0; i < 4; i++) vp[i].Set(v[i][0], v[i][1], v[i][2], U[i], V[i]);
	}

}


//==========================================================================
//
//
//
//==========================================================================

void HWSprite::SplitSprite(HWDrawInfo *di, sector_t * frontsector, bool translucent)
{
	HWSprite copySprite;
	double lightbottom;
	unsigned int i;
	bool put=false;
	TArray<lightlist_t> & lightlist=frontsector->e->XFloor.lightlist;

	for(i=0;i<lightlist.Size();i++)
	{
		// Particles don't go through here so we can safely assume that actor is not nullptr
		if (i<lightlist.Size()-1) lightbottom=lightlist[i+1].plane.ZatPoint(actor);
		else lightbottom=frontsector->floorplane.ZatPoint(actor);

		if (lightbottom<z2) lightbottom=z2;

		if (lightbottom<z1)
		{
			copySprite=*this;
			copySprite.lightlevel = RescaleLightLevel(*lightlist[i].p_lightlevel);
			copySprite.Colormap.CopyLight(lightlist[i].extra_colormap);

			if (di->Level->flags3 & LEVEL3_NOCOLOREDSPRITELIGHTING)
			{
				copySprite.Colormap.Decolorize();
			}

			if (!ThingColor.isWhite())
			{
				copySprite.Colormap.LightColor.r = (copySprite.Colormap.LightColor.r*ThingColor.r) >> 8;
				copySprite.Colormap.LightColor.g = (copySprite.Colormap.LightColor.g*ThingColor.g) >> 8;
				copySprite.Colormap.LightColor.b = (copySprite.Colormap.LightColor.b*ThingColor.b) >> 8;
			}

			z1=copySprite.z2=lightbottom;
			vt=copySprite.vb=copySprite.vt+
				(lightbottom-copySprite.z1)*(copySprite.vb-copySprite.vt)/(z2-copySprite.z1);
			copySprite.PutSprite(di, translucent);
			put=true;
		}
	}
}

//==========================================================================
//
//
//
//==========================================================================

void HWSprite::PerformSpriteClipAdjustment(AActor *thing, const DVector2 &thingpos, float spriteheight)
{
	const float NO_VAL = 100000000.0f;
	bool clipthing = (thing->player || thing->flags3&MF3_ISMONSTER || thing->IsKindOf(NAME_Inventory)) && (thing->flags&MF_ICECORPSE || !(thing->flags&MF_CORPSE));
	bool smarterclip = !clipthing && gl_spriteclip == 3;
	if ((clipthing || gl_spriteclip > 1) && !(thing->flags2 & MF2_FLOATBOB))
	{

		float btm = NO_VAL;
		float top = -NO_VAL;
		extsector_t::xfloor &x = thing->Sector->e->XFloor;

		if (x.ffloors.Size())
		{
			for (unsigned int i = 0; i < x.ffloors.Size(); i++)
			{
				F3DFloor * ff = x.ffloors[i];
				if (ff->flags & FF_THISINSIDE) continue;	// only relevant for software rendering.
				float floorh = ff->top.plane->ZatPoint(thingpos);
				float ceilingh = ff->bottom.plane->ZatPoint(thingpos);
				if (floorh == thing->floorz)
				{
					btm = floorh;
				}
				if (ceilingh == thing->ceilingz)
				{
					top = ceilingh;
				}
				if (btm != NO_VAL && top != -NO_VAL)
				{
					break;
				}
			}
		}
		else if (thing->Sector->GetHeightSec())
		{
			if (thing->flags2&MF2_ONMOBJ && thing->floorz ==
				thing->Sector->heightsec->floorplane.ZatPoint(thingpos))
			{
				btm = thing->floorz;
				top = thing->ceilingz;
			}
		}
		if (btm == NO_VAL)
			btm = thing->Sector->floorplane.ZatPoint(thing) - thing->Floorclip;
		if (top == NO_VAL)
			top = thing->Sector->ceilingplane.ZatPoint(thingpos);

		// +/-1 to account for the one pixel empty frame around the sprite.
		float diffb = (z2+1) - btm;
		float difft = (z1-1) - top;
		if (diffb >= 0 /*|| !gl_sprite_clip_to_floor*/) diffb = 0;
		// Adjust sprites clipping into ceiling and adjust clipping adjustment for tall graphics
		if (smarterclip)
		{
			// Reduce slightly clipping adjustment of corpses
			if (thing->flags & MF_CORPSE || spriteheight > fabs(diffb))
			{
				float ratio = clamp<float>((fabs(diffb) * (float)gl_sclipfactor / (spriteheight + 1)), 0.5, 1.0);
				diffb *= ratio;
			}
			if (!diffb)
			{
				if (difft <= 0) difft = 0;
				if (difft >= (float)gl_sclipthreshold)
				{
					// dumb copy of the above.
					if (!(thing->flags3&MF3_ISMONSTER) || (thing->flags&MF_NOGRAVITY) || (thing->flags&MF_CORPSE) || difft > (float)gl_sclipthreshold)
					{
						difft = 0;
					}
				}
				if (spriteheight > fabs(difft))
				{
					float ratio = clamp<float>((fabs(difft) * (float)gl_sclipfactor / (spriteheight + 1)), 0.5, 1.0);
					difft *= ratio;
				}
				z2 -= difft;
				z1 -= difft;
			}
		}
		if (diffb <= (0 - (float)gl_sclipthreshold))	// such a large displacement can't be correct!
		{
			// for living monsters standing on the floor allow a little more.
			if (!(thing->flags3&MF3_ISMONSTER) || (thing->flags&MF_NOGRAVITY) || (thing->flags&MF_CORPSE) || diffb < (-1.8*(float)gl_sclipthreshold))
			{
				diffb = 0;
			}
		}
		z2 -= diffb;
		z1 -= diffb;
	}
}

//==========================================================================
//
//
//
//==========================================================================

void HWSprite::Process(HWDrawInfo *di, AActor* thing, sector_t * sector, area_t in_area, int thruportal, bool isSpriteShadow)
{
	sector_t rs;
	sector_t * rendersector;

	if (thing == nullptr)
		return;

	// HEADoom fake-light floor/ceiling glows: faded out by distance (like dynamic lights, r_light_distance_cull) or
	// with their light off/dim this tic, they are skipped before any sprite work. Used again below as their alpha.
	float hcGlow = 1.f;
	if (thing->IsKindOf(NAME_HC_FakeLight))
	{
		hcGlow = hw_GlowDistanceFade(thing->Pos(), float(thing->Scale.X * 32.), di->Viewpoint.Pos) * HC_FakeLightNow(thing, di->Viewpoint.TicFrac);
		if (hcGlow <= 0.f) return;
	}

	// Distance culling, ported from LZDoom. 0 disables it.
	// Splitscreen draws every sprite once per view, so it uses a shorter distance (splitscreen_spritedist).
	if (r_sprite_distance_cull > 0.f)
	{
		const double cull = r_sprite_distance_cull * (hw_SplitscreenActive ? double(splitscreen_spritedist) * hw_SplitScale : 1.);
		if ((thing->Pos() - di->Viewpoint.Pos).LengthSquared() > cull * cull)
			return;
	}

	// [ZZ] allow CustomSprite-style direct picnum specification
	bool isPicnumOverride = thing->picnum.isValid();

	// Don't waste time projecting sprites that are definitely not visible.
	if ((thing->sprite == 0 && !isPicnumOverride) || !thing->IsVisibleToPlayer() || ((thing->renderflags & RF_MASKROTATION) && !thing->IsInsideVisibleAngles()))
	{
		return;
	}

#if 0
	if (thing->IsKindOf(NAME_Corona))
	{
		di->Coronas.Push(static_cast<ACorona*>(thing));
		return;
	}
#endif

	const auto &vp = di->Viewpoint;
	AActor *camera = vp.camera;

	const double alpha = thing->InterpolatedAlpha(vp.TicFrac);
	if (thing->renderflags & RF_INVISIBLE || !thing->RenderStyle.IsVisible(alpha))
	{
		if (!(thing->flags & MF_STEALTH) || !di->isStealthVision() || thing == camera)
			return;
	}

	// check renderrequired vs ~r_rendercaps, if anything matches we don't support that feature,
	// check renderhidden vs r_rendercaps, if anything matches we do support that feature and should hide it.
	if ((!r_debug_disable_vis_filter && !!(thing->RenderRequired & ~r_renderercaps)) ||
		(!!(thing->RenderHidden & r_renderercaps)))
		return;

	int spritenum = thing->sprite;
	DVector2 sprscale = thing->InterpolatedScale(vp.TicFrac);
	if (thing->player != nullptr)
	{
		P_CheckPlayerSprite(thing, spritenum, sprscale);
	}

	// [RH] Interpolate the sprite's position to make it look smooth
	DVector3 thingpos = thing->InterpolatedPosition(vp.TicFrac);
	if (thruportal == 1) thingpos += di->Level->Displacements.getOffset(thing->Sector->PortalGroup, sector->PortalGroup);

	AActor *viewmaster = thing;
	if ((thing->flags8 & MF8_MASTERNOSEE) && thing->master != nullptr)
	{
		viewmaster = thing->master;
	}

	// [Nash] filter visibility in mirrors
	bool isInMirror = di->mCurrentPortal && (di->mCurrentPortal->mState->MirrorFlag > 0 || di->mCurrentPortal->mState->PlaneMirrorFlag > 0);
	if (thing->renderflags2 & RF2_INVISIBLEINMIRRORS && isInMirror)
	{
		return;
	}
	else if (thing->renderflags2 & RF2_ONLYVISIBLEINMIRRORS && !isInMirror)
	{
		return;
	}
	// Some added checks if the camera actor is not supposed to be seen. It can happen that some portal setup has this actor in view in which case it may not be skipped here
	if (viewmaster == camera && !vp.showviewer && !isSpriteShadow)	// HEADoom: the player sees their own shadow (hc_shadows_player)
	{
		if (vp.bForceNoViewer || (viewmaster->player && viewmaster->player->crossingPortal)) return;
		DVector3 vieworigin = viewmaster->Pos();
		if (thruportal == 1) vieworigin += di->Level->Displacements.getOffset(viewmaster->Sector->PortalGroup, sector->PortalGroup);
		if (fabs(vieworigin.X - vp.ActorPos.X) < 2 && fabs(vieworigin.Y - vp.ActorPos.Y) < 2) return;

		// Necessary in order to prevent sprite pop-ins with viewpos and models.
		auto* sec = viewmaster->Sector;
		if (sec && !sec->PortalBlocksMovement(sector_t::ceiling))
		{
			double zh = sec->GetPortalPlaneZ(sector_t::ceiling);
			double top = (viewmaster->player ? max<double>(viewmaster->player->viewz, viewmaster->Top()) + 1 : viewmaster->Top());
			if (viewmaster->Z() < zh && top >= zh)
				return;
		}
	}
	// Thing is invisible if close to the camera.
	if (viewmaster->renderflags & RF_MAYBEINVISIBLE)
	{
		DVector3 viewpos = viewmaster->InterpolatedPosition(vp.TicFrac);
		if (thruportal == 1) viewpos += di->Level->Displacements.getOffset(viewmaster->Sector->PortalGroup, sector->PortalGroup);
		if (fabs(viewpos.X - vp.Pos.X) < 32 && fabs(viewpos.Y - vp.Pos.Y) < 32) return;
	}

	modelframe = isPicnumOverride ? nullptr : FindModelFrame(thing, spritenum, thing->frame, !!(thing->flags & MF_DROPPED));
	modelframeflags = modelframe ? modelframe->getFlags(thing->modelData) : 0;
	if (!isSpriteShadow && !thing->Sector->PortalBlocksMovement(sector_t::ceiling)) HW_UpdateVisualHeight(thing, modelframe);

	// Too close to the camera. This doesn't look good if it is a sprite.
	if (fabs(thingpos.X - vp.Pos.X) < 2 && fabs(thingpos.Y - vp.Pos.Y) < 2
		&& vp.Pos.Z >= thingpos.Z - 2 && vp.Pos.Z <= thingpos.Z + thing->Height + 2
		&& !thing->Vel.isZero() && !modelframe && !isSpriteShadow) // exclude vertically moving objects from this check.
	{
		return;
	}

	// don't draw first frame of a player missile
	if (thing->flags&MF_MISSILE)
	{
		if (!(thing->flags7 & MF7_FLYCHEAT) && thing->target == vp.ViewActor && vp.ViewActor != nullptr)
		{
			double speed = thing->Vel.Length();
			if (speed >= thing->target->radius / 2)
			{
				double clipdist = clamp(thing->Speed, thing->target->radius, thing->target->radius * 2);
				if ((thingpos - vp.Pos).LengthSquared() < clipdist * clipdist) return;
			}
		}
		thing->flags7 |= MF7_FLYCHEAT;	// do this only once for the very first frame, but not if it gets into range again.
	}

	if (thruportal != 2 && di->mClipPortal != nullptr)
	{
		int clipres = di->mClipPortal->ClipPoint(thingpos.XY());
		if (clipres == PClip_InFront) return;
	}
	// disabled because almost none of the actual game code is even remotely prepared for this. If desired, use the INTERPOLATE flag.
	if (thing->renderflags & RF_INTERPOLATEANGLES)
		Angles = thing->InterpolatedAngles(vp.TicFrac);
	else
		Angles = thing->Angles;

	if (sector->sectornum != thing->Sector->sectornum && !thruportal)
	{
		// This cannot create a copy in the fake sector cache because it'd interfere with the main thread, so provide a local buffer for the copy.
		// Adding synchronization for this one case would cost more than it might save if the result here could be cached.
		rendersector = hw_FakeFlat(thing->Sector, in_area, false, &rs);
	}
	else
	{
		rendersector = sector;
	}
	topclip = rendersector->PortalBlocksMovement(sector_t::ceiling) ? LARGE_VALUE : rendersector->GetPortalPlaneZ(sector_t::ceiling);
	bottomclip = rendersector->PortalBlocksMovement(sector_t::floor) ? -LARGE_VALUE : rendersector->GetPortalPlaneZ(sector_t::floor);

	uint32_t spritetype = (thing->renderflags & RF_SPRITETYPEMASK);
	x = thingpos.X + thing->WorldOffset.X;
	z = thingpos.Z + thing->WorldOffset.Z;
	y = thingpos.Y + thing->WorldOffset.Y;
	if (spritetype == RF_FACESPRITE) z -= thing->Floorclip; // wall and flat sprites are to be considered di->Level-> geometry so this may not apply.

	if (isSpriteShadow && modelframe && HW_ModelShadowTooLarge(thing, modelframe)) return;
	const secplane_t *shadowSlope = nullptr;
	// snap shadow Z to the floor
	if (isSpriteShadow)
	{
		// HEADoom: the floor under the sprite's center, not floorz (the highest floor the hitbox touches): an enemy
		// vaulting an obstacle had its shadow lifted to the obstacle top and peeking out of it (save peekingshadow)
		sector_t *floorSector;
		F3DFloor *floor;
		z = NextLowestFloorAt(thing->Sector, thingpos.X, thingpos.Y, thingpos.Z + 1, 0, 0, &floorSector, &floor);
		const auto *plane = floor ? floor->top.plane : &floorSector->floorplane;
		if (plane->isSlope()) shadowSlope = plane;
	}
	// [RH] Make floatbobbing a renderer-only effect.
	else
	{
		float fz = thing->GetBobOffset(Net_ModifyObjectFrac(thing, vp.TicFrac));
		z += fz;
	}

	// don't bother drawing sprite shadows if this is a model (it will never look right)
	// HEADoom: a 3D model's shadow is a soft round blob on the floor sized by its radius (HCSHBLOB, CreateVertices)
	// Shadows turn into blobs (one quad, no stencil pass) past hc_shadows_blobfrac of the thing's own draw distance
	// (HW_LodDistance: its size, or its custom LOD); things never hidden by distance (players, monsters, missiles) use
	// hc_shadows_blobdist. hc_shadows_blobonly: always blobs; so does an actor with +ALWAYSBLOB. Nearer, a model gets the flattened model (hc_shadows_models
	// 1, complex mode, alive) or else the blob; a sprite gets its sprite shadow.
	bool hcBlob = false;
	float hcBlobMix = 0;
	if (shadowSlope) hcBlob = modelframe != nullptr;
	else if (isSpriteShadow)
	{
		const double lod = HW_LodDistance(thing);
		const double bd = (lod > 0 ? lod * HC_ShCfg.v[SH_BLOBFRAC] * HC_ShCfg.splitf : HC_ShCfg.v[SH_BLOBDIST]) * (HC_ShCfg.v[SH_BLOBONLY] > 0 ? 0 : 1);
		const double ddx = thingpos.X - vp.Pos.X, ddy = thingpos.Y - vp.Pos.Y;
		const double dd = sqrt(ddx * ddx + ddy * ddy);
		const bool far = dd >= bd;
		// sprites crossfade into the blob over the last 15% before the blob distance (both drawn there)
		hcBlobMix = (bd > 0 && !modelframe) ? clamp(float((dd - bd * 0.85) / (bd * 0.15)), 0.f, 1.f) : 0.f;
		hcBlob = far || (thing->flags9 & MF9_ALWAYSBLOB) || (modelframe && !(HC_ShCfg.v[SH_MODELS] >= 0.5f && HC_ShCfg.v[SH_MODE] > 1.5f && thing->health > 0));
		if (modelframe && !hcBlob)	// a flattened model next to a drop (desk edge, ledge) hangs over it sideways: the blob cuts on every side
		{
			const double r = thing->radius * 1.5;
			for (int k = 0; k < 4 && !hcBlob; k++)
				hcBlob = HC_ShadowClip(thing->Level, thingpos.X, thingpos.Y, z, k == 0 ? r : k == 1 ? -r : 0, k == 2 ? r : k == 3 ? -r : 0, true) < 1.f;
		}
	}
	if (!modelframe)
	{
		bool mirror = false;
		bool backfaced = false;
		DAngle ang = (thingpos - vp.Pos).Angle();
		if (di->Viewpoint.bDoOrtho) ang = vp.Angles.Yaw;
		else if (actor && thing->renderflags2 & RF2_ANGLEDROLL)
		{
			Matrix3x4 rolltilt;
			rolltilt.MakeIdentity();
			DAngle tempang = thing->Angles.Yaw + thing->AngledRollOffset;
			rolltilt.Rotate(tempang.Cos(), tempang.Sin(), 0.0, -thing->Angles.Roll.Degrees());
			tempang = DVector3(rolltilt * FVector3(thingpos - vp.Pos)).Angle();
			backfaced = fabs((ang - tempang).Degrees()) > 90.0;
			if (backfaced) // (ang - tempang).Cos() < 0.0)
			{
				ang = DAngle::fromDeg(180.0) - ang;
			}
		}
		FTextureID patch;
		// [ZZ] add direct picnum override
		if (isPicnumOverride)
		{
			// Animate picnum overrides.
			auto tex = TexMan.GetGameTexture(thing->picnum, true);
			if (tex == nullptr) return;

			if (tex->GetRotations() != 0xFFFF)
			{
				// choose a different rotation based on player view
				spriteframe_t* sprframe = &SpriteFrames[tex->GetRotations()];
				DAngle sprang = thing->GetSpriteAngle(ang, vp.TicFrac);
				angle_t rot;
				if (sprframe->Texture[0] == sprframe->Texture[1])
				{
					if (thing->flags7 & MF7_SPRITEANGLE)
						rot = (thing->SpriteAngle + DAngle::fromDeg(45.0 / 2 * 9)).BAMs() >> 28;
					else
						rot = (sprang - (thing->Angles.Yaw + thing->SpriteRotation) + DAngle::fromDeg(45.0 / 2 * 9)).BAMs() >> 28;
				}
				else
				{
					if (thing->flags7 & MF7_SPRITEANGLE)
						rot = (thing->SpriteAngle + DAngle::fromDeg(45.0 / 2 * 9 - 180.0 / 16)).BAMs() >> 28;
					else
						rot = (sprang - (thing->Angles.Yaw + thing->SpriteRotation) + DAngle::fromDeg(45.0 / 2 * 9 - 180.0 / 16)).BAMs() >> 28;
				}
				auto picnum = sprframe->Texture[rot];
				if (sprframe->Flip & (1 << rot))
				{
					mirror = true;
				}
			}

			patch =  tex->GetID();
		}
		else
		{
			DAngle sprangle;
			int rot;
			if (!(thing->renderflags & RF_FLATSPRITE) || thing->flags7 & MF7_SPRITEANGLE)
			{
				sprangle = thing->GetSpriteAngle(ang, vp.TicFrac);
				rot = isSpriteShadow && thing->player ? 0 : -1;	// HEADoom: the player's shadow is always the front sprite
			}
			else
			{
				// Flat sprites cannot rotate in a predictable manner.
				sprangle = nullAngle;
				rot = 0;
			}
			patch = sprites[spritenum].GetSpriteFrame(thing->frame, rot, sprangle, &mirror, !!(thing->renderflags & RF_SPRITEFLIP));
		}

		if (!patch.isValid() && hcBlob)
		{
			static FTextureID blob = TexMan.CheckForTexture("HCSHBLOB", ETextureType::Any);	// the fake-light glow (LS01A0) as black + alpha
			if (!blob.isValid()) return;
			patch = blob; mirror = false;
		}
		if (!patch.isValid()) return;
		int type = thing->renderflags & RF_SPRITETYPEMASK;
		auto tex = TexMan.GetGameTexture(patch, false);
		if (!tex || !tex->isValid()) return;
		auto& spi = tex->GetSpritePositioning(type == RF_FACESPRITE);

		offx = (float)thing->GetSpriteOffset(false);
		offy = (float)thing->GetSpriteOffset(true);

		vt = spi.GetSpriteVT();
		vb = spi.GetSpriteVB();
		if (thing->renderflags & RF_YFLIP) std::swap(vt, vb);

		auto r = spi.GetSpriteRect();

		// [SP] SpriteFlip
		if (thing->renderflags & RF_SPRITEFLIP)
			thing->renderflags ^= RF_XFLIP;

		if (mirror ^ !!(thing->renderflags & RF_XFLIP))
		{
			r.left = -r.width - r.left;	// mirror the sprite's x-offset
			ul = spi.GetSpriteUL();
			ur = spi.GetSpriteUR();
		}
		else
		{
			ul = spi.GetSpriteUR();
			ur = spi.GetSpriteUL();
		}

		texture = tex;
		if (!texture || !texture->isValid())
			return;

		// Canvas textures are stored upside down
		if (!isPicnumOverride && texture && texture->isHardwareCanvas()) std::swap(vt, vb);

		if (thing->renderflags & RF_SPRITEFLIP) // [SP] Flip back
			thing->renderflags ^= RF_XFLIP;

		// If sprite is isometric, do both vertical scaling and partial rotation to face the camera to compensate for Y-billboarding.
		// Using just rotation (about z=0) might cause tall+slender (high aspect ratio) sprites to clip out of collision box
		// at the top and clip into whatever is behind them from the viewpoint's perspective. - [DVR]
		thing->isoscaleY = 1.0;
		thing->isotheta = vp.HWAngles.Pitch.Degrees();
		if (thing->renderflags2 & RF2_ISOMETRICSPRITES)
		{
			float floordist = thing->radius * vp.floordistfact;
			floordist -= 0.5 * r.width * vp.cotfloor;
			float sineisotheta = floordist / r.height;
			double scl = g_sqrt( 1.0 + sineisotheta * sineisotheta - 2.0 * vp.PitchSin * sineisotheta );
			if ((thing->radius > 0.0) && (scl > fabs(vp.PitchCos)))
			{
				thing->isoscaleY = scl / ( fabs(vp.PitchCos) > 0.01 ? fabs(vp.PitchCos) : 0.01 );
				thing->isotheta = 180.0 * asin( sineisotheta / thing->isoscaleY ) / M_PI;
			}
		}

		r.Scale(sprscale.X, isSpriteShadow ? sprscale.Y * 0.15 * thing->isoscaleY : sprscale.Y * thing->isoscaleY);

		if (((thing->renderflags & RF_ROLLSPRITE) || (thing->renderflags2 & RF2_SQUAREPIXELS)) && !(thing->renderflags2 & RF2_STRETCHPIXELS))
		{
			double ps = di->Level->pixelstretch;
			double mult = 1.0 / sqrt(ps); // shrink slightly
			r.Scale(mult * ps, mult);
		}

		float rightfac = -r.left;
		float leftfac = rightfac - r.width;
		z1 = z - r.top;
		z2 = z1 - r.height;

		float spriteheight = sprscale.Y * r.height * thing->isoscaleY;
		shadowK = 0;
		if (isSpriteShadow)
		{
			const float vdx = x - (float)di->Viewpoint.Pos.X, vdy = y - (float)di->Viewpoint.Pos.Y;
			auto &state = HC_ShadowStateFor(thing, camera);
			if (hcBlob)
			{
				hc_nshadow = 1;
				hc_shadow[0] = { 1, 0, -float(thing->radius) * HC_ShCfg.v[SH_BLOB], 1, &HC_DistanceBlob };
			}
			// pickups and small sprites (20 units or less) keep the plain squashed shadow, no light stretch
			else if (shadowSlope || thing->health <= 0 || HC_ShCfg.v[SH_MODE] < 1.5f || (thing->flags & MF_SPECIAL) || spriteheight <= 20.f * 0.15f)
			{
				hc_nshadow = 1;
				hc_shadow[0] = { 0, 0, 0, 1, &HC_SimpleShadow };
			}
			else
			{
				HC_Shadows(state, thing, thing->Sector, x, y, z, spriteheight / 0.15f, vdx * vdx + vdy * vdy);
				if (hcBlobMix > 0)
				{
					const float m = HC_Smooth(hcBlobMix);
					for (int k = 0; k < hc_nshadow; k++) hc_shadow[k].a *= 1.f - m;
					hc_shadow[hc_nshadow++] = { 1, 0, -float(thing->radius) * HC_ShCfg.v[SH_BLOB], m, &HC_DistanceBlob };
				}
			}
			HC_FadeShadows(state, float(vp.TicFrac), shadowSlope != nullptr);
			if (hc_nshadow == 0) return;
		}

		// Tests show that this doesn't look good for many decorations and corpses
		if (spriteheight > 0 && gl_spriteclip > 0 && (thing->renderflags & RF_SPRITETYPEMASK) == RF_FACESPRITE)
		{
			PerformSpriteClipAdjustment(thing, thingpos.XY(), spriteheight);
		}

		switch (spritetype)
		{
		case RF_FACESPRITE:
		{
			float viewvecX = vp.ViewVector.X;
			float viewvecY = vp.ViewVector.Y;

			x1 = x - viewvecY*leftfac;
			x2 = x - viewvecY*rightfac;
			y1 = y + viewvecX*leftfac;
			y2 = y + viewvecX*rightfac;
			if (thing->renderflags2 & RF2_ISOMETRICSPRITES) // If sprites are drawn from an isometric perspective
			{
				x1 -= viewvecX * thing->radius * MY_SQRT2;
				x2 -= viewvecX * thing->radius * MY_SQRT2;
				y1 -= viewvecY * thing->radius * MY_SQRT2;
				y2 -= viewvecY * thing->radius * MY_SQRT2;
			}
			break;
		}
		case RF_FLATSPRITE:
		{
			float bottomfac = -r.top;
			float topfac = bottomfac - r.height;

			x1 = x + leftfac;
			x2 = x + rightfac;
			y1 = y - topfac;
			y2 = y - bottomfac;
			// [MC] Counteract in case of any potential problems. Tests so far haven't
			// shown any outstanding issues but that doesn't mean they won't appear later
			// when more features are added.
			z1 += offy;
			z2 += offy;
			break;
		}
		case RF_WALLSPRITE:
		{
			float viewvecX = Angles.Yaw.Cos();
			float viewvecY = Angles.Yaw.Sin();

			x1 = x + viewvecY*leftfac;
			x2 = x + viewvecY*rightfac;
			y1 = y - viewvecX*leftfac;
			y2 = y - viewvecX*rightfac;
			break;
		}
		}
	}
	else
	{
		x1 = x2 = x;
		y1 = y2 = y;
		z1 = z2 = z;
		texture = nullptr;
		if (isSpriteShadow)	// flattened model: one per shadow, as long as the thing is tall (DrawSprite)
		{
			const float vdx = x - (float)vp.Pos.X, vdy = y - (float)vp.Pos.Y;
			auto &state = HC_ShadowStateFor(thing, camera);
			if (hcBlob)
			{
				hc_nshadow = 1;
				hc_shadow[0] = { 1, 0, -float(thing->radius) * HC_ShCfg.v[SH_BLOB], 1, &HC_DistanceBlob };
			}
			else
				HC_Shadows(state, thing, thing->Sector, x, y, z, (float)thing->Height, vdx * vdx + vdy * vdy, false);
			HC_FadeShadows(state, float(vp.TicFrac), shadowSlope != nullptr);
			if (hc_nshadow == 0) return;
		}
	}

	depth = (float)((x - vp.Pos.X) * vp.TanCos + (y - vp.Pos.Y) * vp.TanSin);
	if(thing->renderflags2 & RF2_ISOMETRICSPRITES) depth = depth * vp.PitchCos - vp.PitchSin * z2; // Helps with stacking actors with small xy offsets
	if(actor && (thing->renderflags2 & RF2_ANGLEDROLL) && !(thing->renderflags & RF_ROLLCENTER))
	{
		double rollsin = thing->Angles.Roll.Sin();
		DAngle tempang2 = thing->Angles.Yaw + thing->AngledRollOffset + DAngle::fromDeg(rollsin < 0.0
																						? 90.0 : -90.0);
		double r2 = 0.5 * fabs((z2 - z1) * rollsin);
		depth = (float)((x + r2 * tempang2.Cos() - vp.Pos.X) * vp.TanCos
						+ (y + r2 * tempang2.Sin() - vp.Pos.Y) * vp.TanSin);
	}
	if (isSpriteShadow) depth += EQUAL_EPSILON; // always sort shadows behind the sprite.

	if (gl_spriteclip == -1 && (thing->renderflags & RF_SPRITETYPEMASK) == RF_FACESPRITE) // perform anamorphosis
	{
		float minbias = r_spriteclipanamorphicminbias;
		minbias = clamp(minbias, 0.3f, 1.0f);

		float btm = thing->Sector->floorplane.ZatPoint(thing) - thing->Floorclip;
		float top = thing->Sector->ceilingplane.ZatPoint(thingpos);

		float vbtm = thing->Sector->floorplane.ZatPoint(vp.Pos);
		float vtop = thing->Sector->ceilingplane.ZatPoint(vp.Pos);

		float vpx = vp.Pos.X;
		float vpy = vp.Pos.Y;
		float vpz = vp.Pos.Z;

		float tpx = thingpos.X;
		float tpy = thingpos.Y;
		float tpz = thingpos.Z;

		if (!(r_debug_nolimitanamorphoses))
		{
			// this should help prevent clipping through walls ...
			float objradiusbias = 1.f - thing->radius / sqrt((vpx - tpx) * (vpx - tpx) + (vpy - tpy) * (vpy - tpy));
			minbias = max(minbias, objradiusbias);
		}

		float bintersect, tintersect;
		if (z2 < vpz && vbtm < vpz)
			bintersect = min((btm - vpz) / (z2 - vpz), (vbtm - vpz) / (z2 - vpz));
		else
			bintersect = 1.0;

		if (z1 > vpz && vtop > vpz)
			tintersect = min((top - vpz) / (z1 - vpz), (vtop - vpz) / (z1 - vpz));
		else
			tintersect = 1.0;

		if (thing->waterlevel >= 1 && thing->waterlevel <= 2)
			bintersect = tintersect = 1.0f;

		float spbias = clamp(min(bintersect, tintersect), minbias, 1.0f);
		float vpbias = 1.0 - spbias;
		x1 = x1 * spbias + vpx * vpbias;
		y1 = y1 * spbias + vpy * vpbias;
		z1 = z1 * spbias + vpz * vpbias;
		x2 = x2 * spbias + vpx * vpbias;
		y2 = y2 * spbias + vpy * vpbias;
		z2 = z2 * spbias + vpz * vpbias;
	}

	// light calculation

	bool enhancedvision = false;

	// allow disabling of the fullbright flag by a brightmap definition
	// (e.g. to do the gun flashes of Doom's zombies correctly.
	fullbright = (thing->flags5 & MF5_BRIGHT) ||
		((thing->renderflags & RF_FULLBRIGHT) && (!texture || !texture->isFullbrightDisabled()));

	const bool steady = thing->ObjectFlags & OF_ClientSide;
	int ambient = thing->GetLightLevel(rendersector);
	if (steady && ((thing->flags8 & MF8_ADDLIGHTLEVEL) || thing->LightLevel < 0))
		ambient += di->SteadyLight(rendersector, true) - rendersector->GetSpriteLight();
	lightlevel = fullbright ? 255 : RescaleLightLevel(ambient);
	foglevel = clamp(steady ? di->SteadyLight(rendersector, false) : int(rendersector->lightlevel), 0, 255);
	if (!steady) lightlevel = rendersector->CheckSpriteGlow(lightlevel, thingpos);

	ThingColor = (thing->RenderStyle.Flags & STYLEF_ColorIsFixed) ? thing->fillcolor : 0xffffff;
	ThingColor.a = 255;
	RenderStyle = thing->RenderStyle;

	// colormap stuff is a little more complicated here...
	if (di->isFullbrightScene())
	{
		enhancedvision = di->isStealthVision();

		Colormap.Clear();

		if (di->isNightvision())
		{
			if ((thing->IsKindOf(NAME_Inventory) || thing->flags3&MF3_ISMONSTER || thing->flags&MF_MISSILE || thing->flags&MF_CORPSE))
			{
				RenderStyle.Flags |= STYLEF_InvertSource;
			}
		}
	}
	else
	{
		Colormap = rendersector->Colormap;
		if (fullbright)
		{
			if (rendersector == &di->Level->sectors[rendersector->sectornum] || in_area != area_below)
				// under water areas keep their color for fullbright objects
			{
				// Only make the light white but keep everything else (fog, desaturation and Boom colormap.)
				Colormap.MakeWhite();
			}
			else
			{
				// Keep the color, but brighten things a bit so that a difference can be seen.
				Colormap.LightColor.r = (3 * Colormap.LightColor.r + 0xff) / 4;
				Colormap.LightColor.g = (3 * Colormap.LightColor.g + 0xff) / 4;
				Colormap.LightColor.b = (3 * Colormap.LightColor.b + 0xff) / 4;
			}
		}
		else if (di->Level->flags3 & LEVEL3_NOCOLOREDSPRITELIGHTING)
		{
			Colormap.Decolorize();
		}
	}

	translation = thing->Translation;

	OverrideShader = -1;
	trans = alpha;
	hw_styleflags = STYLEHW_Normal;

	if (RenderStyle.BlendOp >= STYLEOP_Fuzz && RenderStyle.BlendOp <= STYLEOP_FuzzOrRevSub)
	{
		RenderStyle.CheckFuzz();
		if (RenderStyle.BlendOp == STYLEOP_Fuzz)
		{
			if (gl_fuzztype != 0 && !(RenderStyle.Flags & STYLEF_InvertSource))
			{
				RenderStyle = LegacyRenderStyles[STYLE_Translucent];
				OverrideShader = SHADER_NoTexture + gl_fuzztype;
				trans = 0.99f;	// trans may not be 1 here
				hw_styleflags = STYLEHW_NoAlphaTest;
			}
			else
			{
				// Without shaders only the standard effect is available.
				RenderStyle.BlendOp = STYLEOP_Shadow;
			}
		}
	}

	if (RenderStyle.Flags & STYLEF_TransSoulsAlpha)
	{
		trans = transsouls;
	}
	else if (RenderStyle.Flags & STYLEF_Alpha1)
	{
		trans = 1.f;
	}
	if (r_UseVanillaTransparency && (thing->renderflags & RF_ZDOOMTRANS))
	{
		// [SP] "canonical transparency" - with the flip of a CVar, disable transparency for Doom objects,
		//   and disable 'additive' translucency for certain objects from other games.
		if (r_UseVanillaTransparency == 1 || AutoTrans.CheckKey(thing->GetClass()->TypeName) != nullptr)
		{
			trans = 1.f;
			RenderStyle.BlendOp = STYLEOP_Add;
			RenderStyle.SrcAlpha = STYLEALPHA_One;
			RenderStyle.DestAlpha = STYLEALPHA_Zero;
		}
	}
	if (trans >= 1.f - FLT_EPSILON && RenderStyle.BlendOp != STYLEOP_Shadow && (
		(RenderStyle.SrcAlpha == STYLEALPHA_One && RenderStyle.DestAlpha == STYLEALPHA_Zero) ||
		(RenderStyle.SrcAlpha == STYLEALPHA_Src && RenderStyle.DestAlpha == STYLEALPHA_InvSrc)
		))
	{
		// This is a non-translucent sprite (i.e. STYLE_Normal or equivalent)
		trans = 1.f;

		if (!gl_sprite_blend || modelframe ||
			(thing->renderflags & (RF_FLATSPRITE | RF_WALLSPRITE)) ||
			(hw_force_cambbpref ? gl_billboard_faces_camera :
			(gl_billboard_faces_camera && !(thing->renderflags2 & RF2_BILLBOARDNOFACECAMERA)) ||
			thing->renderflags2 & RF2_BILLBOARDFACECAMERA))
		{
			RenderStyle.SrcAlpha = STYLEALPHA_One;
			RenderStyle.DestAlpha = STYLEALPHA_Zero;
			hw_styleflags = STYLEHW_Solid;
		}
		else
		{
			RenderStyle.SrcAlpha = STYLEALPHA_Src;
			RenderStyle.DestAlpha = STYLEALPHA_InvSrc;
		}
	}
	if ((texture && texture->GetTranslucency()) || (RenderStyle.Flags & STYLEF_RedIsAlpha) || (modelframe && thing->RenderStyle != DefaultRenderStyle()))
	{
		if (hw_styleflags == STYLEHW_Solid)
		{
			RenderStyle.SrcAlpha = STYLEALPHA_Src;
			RenderStyle.DestAlpha = STYLEALPHA_InvSrc;
		}
		hw_styleflags = STYLEHW_NoAlphaTest;
	}

	if (enhancedvision && gl_enhanced_nightvision)
	{
		if (RenderStyle.BlendOp == STYLEOP_Shadow)
		{
			// enhanced vision makes them more visible!
			trans = 0.5f;
			FRenderStyle rs = RenderStyle;
			RenderStyle = STYLE_Translucent;
			RenderStyle.Flags = rs.Flags;	// Flags must be preserved, at this point it can only be STYLEF_InvertSource
		}
		else if (thing->flags & MF_STEALTH)
		{
			// enhanced vision overcomes stealth!
			if (trans < 0.5f) trans = 0.5f;
		}
	}

	// for sprite shadow, use a translucent stencil renderstyle
	if (isSpriteShadow)
	{
		RenderStyle = STYLE_Stencil;
		ThingColor = MAKEARGB(255, 0, 0, 0);
		// fade shadow progressively as the thing moves higher away from the floor (HEADoom: hc_shadows_alpha)
		// fades out over hc_shadows_fadeheight above the floor it lies on (0 = never)
		const float sa = HC_ShCfg.v[SH_ALPHA], fh = HC_ShCfg.v[SH_FADEH];
		trans *= fh > 0 ? sa * clamp(1.f - float(thingpos.Z - z) / fh, 0.f, 1.f) : sa;
		// fades out over the last hc_shadows_fadedist before hc_shadows_maxdist (none past it, hw_bsp.cpp)
		const float vx = float(thingpos.X - vp.Pos.X), vy = float(thingpos.Y - vp.Pos.Y), md = HC_ShCfg.v[SH_MAXDIST];
		trans *= clamp((md - sqrtf(vx * vx + vy * vy)) / max(HC_ShCfg.v[SH_FADEDIST], 1.f), 0.f, 1.f);
		if (trans * max(1.f, clamp(HC_ShCfg.v[SH_BLOBALPHA], 0.f, 3.f)) <= 0.004f) return;
		hw_styleflags = STYLEHW_NoAlphaTest;
	}

	// HEADoom fake-light floor/ceiling glows fade out like dynamic lights (r_light_distance_cull)
	if (hcGlow != 1.f)
	{
		trans *= hcGlow;
		if (trans == 0.0f) return;
	}
	// HC_FakeHaze (an additive light's glow) stays a tinted additive haze, as that light adds one (material_normal.fp)
	if (thing->GetClass()->TypeName == NAME_HC_FakeLight)
	{
		// brighten the floor under it like a dynamic light, as the wall glows do (hw_decal.cpp):
		// floor x (1 + texture x color x alpha); the alpha goes into the color, capped at twice as bright.
		// Divided by the room's light (216 = LIGHTREF in fakelights.zc): a dynamic light adds to the room's light,
		// so it brightens a dark room more
		// Up to 1.4 like a dynamic light's cap (material_normal.fp): the part above 1 goes in as dynamic light in
		// DrawSprite, carried there in trans (the blend ignores the alpha)
		const float k = min(trans * 216.f / clamp<float>(thing->Sector->lightlevel, 32.f, 255.f), 1.4f);
		const float k1 = min(k, 1.f);
		const PalEntry fc = thing->fillcolor;
		ThingColor = PalEntry(255, uint8_t(fc.r * k1), uint8_t(fc.g * k1), uint8_t(fc.b * k1));
		RenderStyle = LegacyRenderStyles[STYLE_Add];
		RenderStyle.SrcAlpha = STYLEALPHA_DstCol;
		RenderStyle.DestAlpha = STYLEALPHA_One;
		trans = max(k, 1.f);
	}
	if (trans == 0.0f) return;

	// end of light calculation

	actor = thing;
	index = thing->SpawnOrder;

	// sprite shadows should have a fixed index of -1 (ensuring they're drawn behind particles which have index 0)
	// sorting should be irrelevant since they're always translucent
	if (isSpriteShadow)
	{
		index = -1;	// HEADoom: -2 = model blob, soft edge: stays out of HC_DrawShadows (its first-wins stencil would cut it)
	}

	particle = nullptr;

	const bool drawWithXYBillboard = (!(actor->renderflags & RF_FORCEYBILLBOARD)
		&& (actor->renderflags & RF_SPRITETYPEMASK) == RF_FACESPRITE
		&& (gl_billboard_mode == 1 || actor->renderflags & RF_FORCEXYBILLBOARD));


	// no light splitting when:
	// 1. no lightlist
	// 2. any fixed colormap
	// 3. any bright object
	// 4. any with render style shadow (which doesn't use the sector light)
	// 5. anything with render style reverse subtract (light effect is not what would be desired here)
	if (!isSpriteShadow && !steady && thing->Sector->e->XFloor.lightlist.Size() != 0 && !di->isFullbrightScene() && !fullbright &&	// HEADoom: shadows lie on one floor, never split
		RenderStyle.BlendOp != STYLEOP_Shadow && RenderStyle.BlendOp != STYLEOP_RevSub)
	{
		if (screen->hwcaps & RFL_NO_CLIP_PLANES)	// on old hardware we are rather limited...
		{
			lightlist = nullptr;
			if (!drawWithXYBillboard && !modelframe)
			{
				SplitSprite(di, thing->Sector, hw_styleflags != STYLEHW_Solid);
			}
		}
		else
		{
			lightlist = &thing->Sector->e->XFloor.lightlist;
		}
	}
	else
	{
		lightlist = nullptr;
	}

	if (isSpriteShadow)	// HEADoom: one sprite per shadow (HC_Shadows), each with its own direction, length and alpha
	{
		const float t0 = trans;
		const float blobAlpha = clamp(HC_ShCfg.v[SH_BLOBALPHA], 0.f, 3.f);
		const int n = hc_nshadow;
		HCShadow sh[HC_ShadowSlots];
		memcpy(sh, hc_shadow, n * sizeof(HCShadow));
		for (int k = 0; k < n; k++)
		{
			shadowDX = sh[k].dx; shadowDY = sh[k].dy; shadowLen = sh[k].len;
			if (shadowSlope && shadowLen < 0)
			{
				const auto &normal = shadowSlope->Normal();
				shadowDX = float(-normal.X / normal.Z);
				shadowDY = float(-normal.Y / normal.Z);
			}
			else if (shadowLen < 0) shadowDX = shadowDY = 0;
			shadowK = shadowLen != 0 ? 1 : 0;
			trans = t0 * sh[k].a;
			index = -1;
			if (shadowLen < 0)
			{
				static FTextureID blobid = TexMan.CheckForTexture("HCSHBLOB", ETextureType::Any);
				auto btex = blobid.isValid() ? TexMan.GetGameTexture(blobid, false) : nullptr;
				if (!btex || !btex->isValid()) continue;
				trans = clamp(trans * blobAlpha, 0.f, 1.f);
				if (trans <= 0 || t0 * blobAlpha <= 0.004f) continue;
				if (sh[k].id == &HC_DistanceBlob && (hcBlob || modelframe)) index = -2;
				const auto model = modelframe;
				const auto t = texture; const float u0 = ul, u1 = ur, v0 = vt, v1 = vb;
				modelframe = nullptr;
				auto &bspi = btex->GetSpritePositioning(true);
				texture = btex; ul = bspi.GetSpriteUL(); ur = bspi.GetSpriteUR(); vt = bspi.GetSpriteVT(); vb = bspi.GetSpriteVB();
				PutSprite(di, true);
				modelframe = model;
				texture = t; ul = u0; ur = u1; vt = v0; vb = v1;
				continue;
			}
			if (t0 > 0.004f) PutSprite(di, true);
		}
		rendered_sprites++;
		return;
	}
	PutSprite(di, hw_styleflags != STYLEHW_Solid);
	rendered_sprites++;
}


//==========================================================================
//
//
//
//==========================================================================

void HWSprite::ProcessParticle(HWDrawInfo *di, particle_t *particle, sector_t *sector, DVisualThinker *spr)//, int shade, int fakeside)
{
	if (!particle || particle->alpha <= 0)
		return;

	// Splitscreen draws every particle once per view: skip every other one that isn't close to this
	// view's player. Chosen by the particle's slot, so a particle is always shown or always hidden.
	if (r_particlethin >= 2 || (r_particlethin == 1 && hw_SplitscreenActive))
	{
		const double neard = 256.;
		const DVector3 d = DVector3(particle->Pos) - di->Viewpoint.Pos;
		const uintptr_t key = spr ? uintptr_t(spr) >> 6 : uintptr_t(particle - di->Level->Particles.Data());
		if ((key & 1) && d.LengthSquared() > neard * neard)
			return;
	}

	if (spr && !spr->ValidTexture())
		return;

	float distfade = 1.f;
	if (r_particledrawdist > 0)
	{
		const double maxd = r_particledrawdist * (hw_SplitscreenActive ? hw_SplitScale : 1.f);
		const double d2 = (DVector3(particle->Pos) - di->Viewpoint.Pos).LengthSquared();
		if (d2 >= maxd * maxd) return;
		const double fadestart = maxd * 0.8;
		if (d2 > fadestart * fadestart) distfade = float((maxd - sqrt(d2)) / (maxd - fadestart));
	}

	int ambient = di->SteadyLight(sector, true);
	if (spr && (spr->flags & VTF_AddLightLevel)) ambient += spr->LightLevel;
	else if (spr && spr->LightLevel >= 0) ambient = spr->LightLevel;
	lightlevel = RescaleLightLevel(ambient);
	foglevel = clamp(di->SteadyLight(sector, false), 0, 255);

	trans = particle->alpha * distfade;
	OverrideShader = (particle->flags & SPF_ALLOWSHADERS) ? -1 : 0;
	modelframe = nullptr;
	texture = nullptr;
	topclip = LARGE_VALUE;
	bottomclip = -LARGE_VALUE;
	index = 0;
	actor = nullptr;
	this->particle = particle;
	fullbright = particle->flags & SPF_FULLBRIGHT;

	if (di->isFullbrightScene())
	{
		Colormap.Clear();
	}
	else if (!(particle->flags & SPF_FULLBRIGHT))
	{
		Colormap = sector->Colormap;
		if (di->Level->flags3 & LEVEL3_NOCOLOREDSPRITELIGHTING)
		{
			Colormap.Decolorize();	// ZDoom never applies colored light to particles.
		}
	}
	else
	{
		lightlevel = 255;
		Colormap = sector->Colormap;
		Colormap.ClearColor();
	}

	if(particle->style != STYLE_None)
	{
		RenderStyle = particle->style;
	}
	else
	{
		RenderStyle = STYLE_Translucent;
	}

	ThingColor = particle->color;
	ThingColor.a = 255;
	const auto& vp = di->Viewpoint;

	double timefrac = Net_ModifyParticleFrac(particle, vp.TicFrac);
	if (paused || (di->Level->isFrozen() && !(particle->flags & SPF_NOTIMEFREEZE)))
		timefrac = 0.;


	if (spr && !(spr->flags & VTF_IsParticle))
	{
		AdjustVisualThinker(di, spr, sector);
	}
	else
	{
		bool has_texture = false;
		bool custom_animated_texture = false;
		int particle_style = 0;
		float size = particle->size;
		if (!spr)
		{
			has_texture = particle->texture.isValid();
			custom_animated_texture = (particle->flags & SPF_LOCAL_ANIM) && particle->animData.ok;
			particle_style = has_texture ? 2 : gl_particles_style; // Treat custom texture the same as smooth particles
		}
		else
		{
			size = float(spr->Scale.X);
			const int ptype = spr->GetParticleType();
			particle_style = (ptype != PT_DEFAULT) ? ptype : gl_particles_style;
		}
		// [BB] Load the texture for round or smooth particles
		if (particle_style)
		{
			FTextureID lump;
			if (particle_style == 1)
			{
				lump = TexMan.glPart2;
			}
			else if (particle_style == 2)
			{
				if(custom_animated_texture)
				{
					lump = TexAnim.UpdateStandaloneAnimation(particle->animData, di->Level->LocalWorldTimer + timefrac);
				}
				else if(has_texture)
				{
					lump = particle->texture;
				}
				else
				{
					lump = TexMan.glPart;
				}
			}
			else
			{
				lump.SetNull();
			}

			if (lump.isValid())
			{
				translation = NO_TRANSLATION;

				ul = vt = 0;
				ur = vb = 1;

				texture = TexMan.GetGameTexture(lump, !custom_animated_texture);
			}
		}


		float xvf = (particle->Vel.X) * timefrac;
		float yvf = (particle->Vel.Y) * timefrac;
		float zvf = (particle->Vel.Z) * timefrac;

		offx = 0.f;
		offy = 0.f;

		x = float(particle->Pos.X) + xvf;
		y = float(particle->Pos.Y) + yvf;
		z = float(particle->Pos.Z) + zvf;

		if(particle->flags & SPF_ROLL)
		{
			float rvf = (particle->RollVel) * timefrac;
			Angles.Roll = TAngle<double>::fromDeg(particle->Roll + rvf);
		}

		float factor;
		if (particle_style == 1) factor = 1.3f / 7.f;
		else if (particle_style == 2) factor = 2.5f / 7.f;
		else factor = 1 / 7.f;
		float scalefac= size * factor;

		float ps = di->Level->pixelstretch;

		scalefac /= sqrt(ps); // shrink it slightly to account for the stretch

		float viewvecX = vp.ViewVector.X * scalefac * ps;
		float viewvecY = vp.ViewVector.Y * scalefac;

		x1=x+viewvecY;
		x2=x-viewvecY;
		y1=y-viewvecX;
		y2=y+viewvecX;
		z1=z-scalefac;
		z2=z+scalefac;

		depth = (float)((x - vp.Pos.X) * vp.TanCos + (y - vp.Pos.Y) * vp.TanSin);

		// [BB] Translucent particles have to be rendered without the alpha test.
		if (particle_style != 2 && trans>=1.0f-FLT_EPSILON) hw_styleflags = STYLEHW_Solid;
		else hw_styleflags = STYLEHW_NoAlphaTest;
	}

	lightlist = nullptr;

	PutSprite(di, hw_styleflags != STYLEHW_Solid);
	rendered_sprites++;
}

// [MC] VisualThinkers are to be rendered akin to actor sprites. The reason this whole system
// is hitching a ride on particle_t is because of the large number of checks with
// HWSprite elsewhere in the draw lists.
void HWSprite::AdjustVisualThinker(HWDrawInfo* di, DVisualThinker* spr, sector_t* sector)
{
	translation = spr->Translation;

	const auto& vp = di->Viewpoint;
	double timefrac = Net_ModifyObjectFrac(spr, vp.TicFrac);

	if (paused || spr->isFrozen())
		timefrac = 0.;

	bool custom_anim = ((spr->PT.flags & SPF_LOCAL_ANIM) && spr->PT.animData.ok);

	texture = TexMan.GetGameTexture(
			custom_anim
			? TexAnim.UpdateStandaloneAnimation(spr->PT.animData, di->Level->LocalWorldTimer + timefrac)
			: spr->PT.texture, !custom_anim);

	if (spr->flags & VTF_DontInterpolate)
		timefrac = 0.;

	FVector3 interp = spr->InterpolatedPosition(timefrac);
	x = interp.X;
	y = interp.Y;
	z = interp.Z;

	offx = (float)spr->GetOffset(false);
	offy = (float)spr->GetOffset(true);

	if (spr->PT.flags & SPF_ROLL)
		Angles.Roll = TAngle<double>::fromDeg(spr->InterpolatedRoll(timefrac));

	auto& spi = texture->GetSpritePositioning(0);

	vt = spi.GetSpriteVT();
	vb = spi.GetSpriteVB();
	ul = spi.GetSpriteUR();
	ur = spi.GetSpriteUL();

	auto r = spi.GetSpriteRect();
	r.Scale(spr->Scale.X, spr->Scale.Y);

	if ((spr->PT.flags & SPF_ROLL) && !(spr->PT.flags & SPF_STRETCHPIXELS))
	{
		double ps = di->Level->pixelstretch;
		double mult = 1.0 / sqrt(ps); // shrink slightly
		r.Scale(mult * ps, mult);
	}
	if (spr->flags & VTF_FlipX)
	{
		std::swap(ul,ur);
		r.left = -r.width - r.left;	// mirror the sprite's x-offset
	}
	if (spr->flags & VTF_FlipY)	std::swap(vt,vb);

	float viewvecX = vp.ViewVector.X;
	float viewvecY = vp.ViewVector.Y;
	float rightfac = -r.left;
	float leftfac = rightfac - r.width;

	x1 = x - viewvecY * leftfac;
	x2 = x - viewvecY * rightfac;
	y1 = y + viewvecX * leftfac;
	y2 = y + viewvecX * rightfac;
	z1 = z - r.top;
	z2 = z1 - r.height;

	depth = (float)((x - vp.Pos.X) * vp.TanCos + (y - vp.Pos.Y) * vp.TanSin);

	// [BB] Translucent particles have to be rendered without the alpha test.
	hw_styleflags = STYLEHW_NoAlphaTest;
}

//==========================================================================
//
//
//
//==========================================================================

void HWDrawInfo::ProcessActorsInPortal(FLinePortalSpan *glport, area_t in_area)
{
	TMap<AActor*, bool> processcheck;
	if (glport->validcount == validcount) return;	// only process once per frame
	glport->validcount = validcount;
	const auto &vp = Viewpoint;
	for (auto port : glport->lines)
	{
		line_t *line = port->mOrigin;
		if (line->isLinePortal())	// only crossable ones
		{
			FLinePortal *port2 = port->mDestination->getPortal();
			// process only if the other side links back to this one.
			if (port2 != nullptr && port->mDestination == port2->mOrigin && port->mOrigin == port2->mDestination)
			{
				for (portnode_t *node = port->lineportal_thinglist; node != nullptr; node = node->m_snext)
				{
					AActor *th = node->m_thing;

					// process each actor only once per portal.
					bool *check = processcheck.CheckKey(th);
					if (check && *check) continue;
					processcheck[th] = true;

					DAngle savedangle = th->Angles.Yaw;
					DVector3 savedpos = th->Pos();
					DVector3 newpos = savedpos;
					sector_t fakesector;

					if (!vp.showviewer)
					{
						AActor *viewmaster = th;
						if ((th->flags8 & MF8_MASTERNOSEE) && th->master != nullptr)
						{
							viewmaster = th->master;
						}

						if (viewmaster == vp.camera)
						{
							DVector3 vieworigin = viewmaster->Pos();

							if (fabs(vieworigin.X - vp.ActorPos.X) < 2 && fabs(vieworigin.Y - vp.ActorPos.Y) < 2)
							{
								// Same as the original position
								continue;
							}

							P_TranslatePortalXY(line, vieworigin.X, vieworigin.Y);
							P_TranslatePortalZ(line, vieworigin.Z);

							if (fabs(vieworigin.X - vp.ActorPos.X) < 2 && fabs(vieworigin.Y - vp.ActorPos.Y) < 2)
							{
								// Same as the translated position
								// (This is required for MASTERNOSEE actors with 3D models)
								continue;
							}
						}
					}

					P_TranslatePortalXY(line, newpos.X, newpos.Y);
					P_TranslatePortalZ(line, newpos.Z);
					P_TranslatePortalAngle(line, th->Angles.Yaw);
					th->SetXYZ(newpos);
					th->Prev += newpos - savedpos;

					HWSprite spr;

					// [Nash] draw sprite shadow
					if (R_ShouldDrawSpriteShadow(th))
					{
						spr.Process(this, th, hw_FakeFlat(th->Sector, in_area, false, &fakesector), in_area, 2, true);
					}

					// This is called from the worker thread and must not alter the fake sector cache.
					spr.Process(this, th, hw_FakeFlat(th->Sector, in_area, false, &fakesector), in_area, 2);
					th->Angles.Yaw = savedangle;
					th->SetXYZ(savedpos);
					th->Prev -= newpos - savedpos;
				}
			}
		}
	}
}

//==========================================================================
//
// HEADoom: the fake-light floor/ceiling glows (GLDL_GLOWS) in a few draw calls. Each glow was a full DrawSprite
// (state setup + one draw, 50 in MAPLIGHT). They are all fullbright, blend dst * (1 + src) and write no depth, so
// the order does not change the picture: glows that share texture, fog and sector add-color are sorted together
// and drawn as one, each glow's color in its vertices (HC_TEXF_VERTEXTINT, as the wall glows in hw_decal.cpp).
// Its brightness above 1 (dynamic light in DrawSprite: clamp(1 + trans - 1, 0, 1.4)) is folded into that color;
// glows with a light that is not plain white keep DrawSprite. Switch: gl_glowbatch 0.
//
//==========================================================================
EXTERN_CVAR(Bool, gl_glowbatch)

static bool HC_GlowSpriteBatchable(HWSprite *s)
{
	return s->actor && !s->modelframe && s->fullbright && !s->lightlist && s->texture && s->texture->GetTranslucency() &&
		s->topclip == LARGE_VALUE && s->bottomclip == -LARGE_VALUE && s->shadowK <= 0 && s->trans <= 1.4f &&
		s->hw_styleflags != STYLEHW_NoAlphaTest && !(s->RenderStyle.Flags & STYLEF_FadeToBlack) &&
		s->RenderStyle.BlendOp == STYLEOP_Add && s->RenderStyle.SrcAlpha == STYLEALPHA_DstCol && s->RenderStyle.DestAlpha == STYLEALPHA_One &&
		(s->Colormap.LightColor.d & 0xffffff) == 0xffffff && s->Colormap.Desaturation == 0 && s->actor->Sector;
}

static auto HC_GlowSpriteKey(HWSprite *s)
{
	const FColormap &c = s->Colormap;
	return std::make_tuple((uintptr_t)s->texture, s->translation.index(), s->OverrideShader, s->lightlevel, (uint32_t)c.FadeColor.d,
		c.BlendFactor, c.FogDensity, (uint32_t)s->actor->Sector->AdditiveColors[sector_t::sprites].d);
}

void HC_DrawGlowSprites(HWDrawInfo *di, FRenderState &state, HWDrawList &list)
{
	static TArray<HWSprite *> batch;	// render thread only
	batch.Clear();
	for (auto &item : list.drawitems)
	{
		if (item.rendertype != DrawType_SPRITE) continue;
		HWSprite *s = list.sprites[item.index];
		if (gl_glowbatch && HC_GlowSpriteBatchable(s)) batch.Push(s);
		else s->DrawSprite(di, state, true);
	}
	if (batch.Size() == 0) return;
	if (batch.Size() == 1) { batch[0]->DrawSprite(di, state, true); return; }
	std::sort(&batch[0], &batch[0] + batch.Size(), [](HWSprite *a, HWSprite *b) { return HC_GlowSpriteKey(a) < HC_GlowSpriteKey(b); });
	static const int order[6] = { 0, 1, 2, 2, 1, 3 };	// DrawSprite's triangle strip as two triangles
	for (unsigned start = 0; start < batch.Size();)
	{
		unsigned end = start + 1;
		while (end < batch.Size() && HC_GlowSpriteKey(batch[end]) == HC_GlowSpriteKey(batch[start])) end++;
		HWSprite *b0 = batch[start];
		if (end - start == 1) { b0->DrawSprite(di, state, true); start = end; continue; }
		auto verts = screen->mVertexData->AllocVertices((end - start) * 6);
		FFlatVertex *v = verts.first;
		for (unsigned i = start; i < end; i++)
		{
			HWSprite *s = batch[i];
			FVector3 p[4];
			s->CalculateVertices(di, p, &di->Viewpoint.Pos);
			const float uv[4][2] = { { s->ul, s->vt }, { s->ur, s->vt }, { s->ul, s->vb }, { s->ur, s->vb } };
			const float k = max(s->trans, 1.f) / 255.f;
			const float r = s->ThingColor.r * k, g = s->ThingColor.g * k, b = s->ThingColor.b * k;
			for (int j : order) (v++)->Set(p[j][0], p[j][1], p[j][2], uv[j][0], uv[j][1], r, g, -1.f - b);
		}
		// the state DrawSprite sets for one of these glows
		state.SetRenderStyle(b0->RenderStyle);
		state.SetTextureMode(b0->RenderStyle);
		state.SetTextureMode(state.GetTextureMode() | 0x100000);	// HC_TEXF_VERTEXTINT (hw_decal.cpp, main.fp)
		state.AlphaFunc(Alpha_Greater, 0.f);
		state.SetObjectColor(0xffffffff);
		state.SetAddColor(b0->actor->Sector->AdditiveColors[sector_t::sprites] | 0xff000000);
		SetColor(state, di->Level, di->lightmode, b0->lightlevel, 0, di->isFullbrightScene(), b0->Colormap, 1.f);
		const int foglevel = b0->Colormap.FadeColor.isBlack() ? b0->lightlevel : b0->foglevel;
		SetFog(state, di->Level, di->lightmode, foglevel, 0, di->isFullbrightScene(), &b0->Colormap, true);
		state.SetMaterial(b0->texture, UF_Sprite, CTF_ActorScale, b0->texture->isNoMipmap() ? CLAMP_XY_NOMIP : CLAMP_XY, b0->translation, b0->OverrideShader);
		state.SetNormal(0, 0, 0);
		state.SetLightIndex(-1);
		state.Draw(DT_Triangles, verts.second, (end - start) * 6);
		// what DrawSprite leaves behind
		state.EnableBrightmap(true);
		state.SetRenderStyle(STYLE_Translucent);
		state.SetTextureMode(TM_NORMAL);
		state.ClearDepthBias();
		state.SetObjectColor(0xffffffff);
		state.SetAddColor(0);
		state.EnableTexture(true);
		state.SetDynLight(0, 0, 0);
		start = end;
	}
}

//==========================================================================
//
// HEADoom: effect sprites (visual thinkers and particles: debris, casings, sparks, smoke) in few draw calls.
// Each one was a DrawSprite: state setup + one draw. Two ways, both keep the picture:
// - Runs: in the depth-sorted translucent list, effects that come one after another with the same state are drawn
//   as one call, in the same order (HC_EffectRunAdd / HC_EffectRunFlush, called from HWDrawList::DoDraw).
// - Opaque pieces (normal style, full alpha, texture without soft edges: debris, casings) are taken out of the
//   sorted list and drawn before it with depth writes on, sorted by state (HC_DrawOpaqueEffects). Opaque with depth
//   gives the same picture in any order, against the translucent things too.
// The sprite light each one gets in DrawSprite (dynamic lights near it, fake lights) goes in its vertices
// (main.fp hcDynLight), so effects in different light still share a call. Switch: gl_fxbatch 0.
//
//==========================================================================
CVAR(Bool, gl_fxbatch, true, 0)
extern int hc_fx_sprites, hc_fx_draws;	// hw_clock.cpp (bench)

static sector_t *HC_EffectSector(HWSprite *s) { return s->particle && s->particle->subsector ? s->particle->subsector->sector : nullptr; }

static bool HC_EffectBatchable(HWSprite *s)
{
	return gl_fxbatch && !s->actor && s->particle && s->texture && !s->modelframe && !s->lightlist && s->dynlightindex == -1 &&
		s->topclip == LARGE_VALUE && s->bottomclip == -LARGE_VALUE && s->shadowK <= 0 &&
		s->RenderStyle.BlendOp == STYLEOP_Add && !(s->RenderStyle.Flags & STYLEF_FadeToBlack) && HC_EffectSector(s);
}

static bool HC_EffectOpaque(HWSprite *s)
{
	return s->trans >= 1.f && !s->texture->GetTranslucency() &&	// hw_styleflags is NoAlphaTest for every textured visual thinker
		s->RenderStyle.SrcAlpha == STYLEALPHA_Src && s->RenderStyle.DestAlpha == STYLEALPHA_InvSrc;
}

static auto HC_EffectKey(HWDrawInfo *di, HWSprite *s)
{
	sector_t *sec = HC_EffectSector(s);
	const FColormap &c = s->Colormap;
	return std::make_tuple((uintptr_t)s->texture, s->translation.index(), s->OverrideShader, s->RenderStyle.AsDWORD, s->hw_styleflags,
		s->fullbright, s->lightlevel, s->foglevel, s->trans, s->ThingColor.a, (uint32_t)sec->AdditiveColors[sector_t::sprites].d,
		(uint32_t)c.LightColor.d, (uint32_t)c.FadeColor.d, c.Desaturation, c.BlendFactor, c.FogDensity);
}

// one run: same key, drawn with the state DrawSprite sets for its first sprite
static void HC_FlushEffectRun(HWDrawInfo *di, FRenderState &state, TArray<HWSprite *> &run, bool opaque = false)
{
	if (run.Size() == 0) return;
	if (run.Size() == 1 && !opaque) { run[0]->DrawSprite(di, state, true); run.Clear(); return; }
	auto verts = screen->mVertexData->AllocVertices(run.Size() * 6);
	FFlatVertex *v = verts.first;
	static const int order[6] = { 0, 1, 2, 2, 1, 3 };	// DrawSprite's triangle strip as two triangles
	const bool lit = !di->isFullbrightScene() && !run[0]->fullbright;
	unsigned n = 0;
	int bias = -1;	// flat sprites (lying debris) need DrawSprite's depth bias: the run takes the first one's, others draw alone
	static TArray<HWSprite *> alone;
	alone.Clear();
	for (auto s : run)
	{
		FVector3 p[4];
		const int pb = s->CalculateVertices(di, p, &di->Viewpoint.Pos);
		if (bias < 0) bias = pb;
		if (pb != bias) { alone.Push(s); continue; }
		sector_t *ss = HC_EffectSector(s);
		const PalEntry col = s->fullbright ? s->ThingColor : s->ThingColor.Modulate(ss->GetRenderSpecialColor(sector_t::sprites));
		float e[3];	// main.fp hcFxRaw: color byte with a zero dynamic-light contribution
		const uint8_t cb[3] = { col.r, col.g, col.b };
		for (int k = 0; k < 3; k++) e[k] = float(cb[k]);
		const float uv[4][2] = { { s->ul, s->vt }, { s->ur, s->vt }, { s->ul, s->vb }, { s->ur, s->vb } };
		for (int j : order) (v++)->Set(p[j][0], p[j][1], p[j][2], uv[j][0], uv[j][1], e[0], e[1], -1.f - e[2]);
		n++;
	}
	HWSprite *b0 = run[0];
	sector_t *sec = HC_EffectSector(b0);
	if (n > 0)
	{
		state.SetRenderStyle(b0->RenderStyle);
		state.SetTextureMode(b0->RenderStyle);
		state.SetTextureMode(state.GetTextureMode() | 0x200000);	// sprite light from the vertices (main.fp hcDynLight)
		if (opaque) state.AlphaFunc(Alpha_GEqual, gl_mask_sprite_threshold);	// depth is written: clear texels must not
		else if (b0->hw_styleflags == STYLEHW_NoAlphaTest) state.AlphaFunc(Alpha_GEqual, 0.f);
		else if (!b0->texture->GetTranslucency()) state.AlphaFunc(Alpha_GEqual, gl_mask_sprite_threshold);
		else state.AlphaFunc(Alpha_Greater, 0.f);
		state.SetDynLight(0, 0, 0);
		state.SetObjectColor(PalEntry(b0->ThingColor.a, 255, 255, 255));	// rgb from the vertices (main.fp hcObjColor)
		state.SetAddColor(sec->AdditiveColors[sector_t::sprites] | 0xff000000);
		const int rel = b0->fullbright ? 0 : getExtraLight();
		SetColor(state, di->Level, di->lightmode, b0->lightlevel, rel, di->isFullbrightScene(), b0->Colormap, b0->trans);
		const bool additivefog = b0->RenderStyle.DestAlpha == STYLEALPHA_One;
		const int foglevel = b0->Colormap.FadeColor.isBlack() ? b0->lightlevel : b0->foglevel;
		SetFog(state, di->Level, di->lightmode, foglevel, rel, di->isFullbrightScene(), &b0->Colormap, additivefog);
		state.SetMaterial(b0->texture, UF_Sprite, CTF_ActorScale, b0->texture->isNoMipmap() ? CLAMP_XY_NOMIP : CLAMP_XY, b0->translation, b0->OverrideShader);
		state.SetNormal(0, 0, 0);
		state.SetLightIndex(-1);
		hc_fx_sprites += n; hc_fx_draws++;
		if (bias > 0) state.SetDepthBias(-1, -128);
		state.Draw(DT_Triangles, verts.second, n * 6);
		state.ClearDepthBias();
		// what DrawSprite leaves behind
		state.EnableBrightmap(true);
		state.SetRenderStyle(STYLE_Translucent);
		state.SetTextureMode(TM_NORMAL);
		state.SetObjectColor(0xffffffff);
		state.SetAddColor(0);
		state.EnableTexture(true);
		state.SetDynLight(0, 0, 0);
	}
	TArray<HWSprite *> rest = alone;	// the recursive call below clears the static list
	for (auto s : rest) { if (opaque) { run.Clear(); run.Push(s); HC_FlushEffectRun(di, state, run, true); } else s->DrawSprite(di, state, true); }	// opaque: depth bias differs, own call
	run.Clear();
}

void HC_EffectRunFlush(HWDrawInfo *di, FRenderState &state);
static TArray<HWSprite *> hc_fxrun;	// render thread only
static float hc_fxclip[2];

// Sorted list: true = taken into the current run (drawn later, before anything that is not in it)
bool HC_EffectRunAdd(HWDrawInfo *di, FRenderState &state, HWSprite *s)
{
	float clip[2];
	state.GetClipSplit(clip);
	if (!HC_EffectBatchable(s)) { HC_EffectRunFlush(di, state); return false; }
	if (hc_fxrun.Size() > 0 && (clip[0] != hc_fxclip[0] || clip[1] != hc_fxclip[1] || HC_EffectKey(di, hc_fxrun[0]) != HC_EffectKey(di, s)))
		HC_EffectRunFlush(di, state);
	if (hc_fxrun.Size() == 0) { hc_fxclip[0] = clip[0]; hc_fxclip[1] = clip[1]; }
	hc_fxrun.Push(s);
	return true;
}

void HC_EffectRunFlush(HWDrawInfo *di, FRenderState &state)
{
	if (hc_fxrun.Size() == 0) return;
	float clip[2];
	state.GetClipSplit(clip);
	state.SetClipSplit(hc_fxclip);	// the clip planes the run was drawn under
	HC_FlushEffectRun(di, state, hc_fxrun);
	state.SetClipSplit(clip);
}

// Before the sorted translucent list is sorted: its opaque effects drawn now, sorted by state, with depth writes.
// HEADoom: sprite shadows (index -1) taken out of the translucent list and drawn here, strongest first, with the stencil
// so each pixel is darkened once: where shadows overlap (one thing's several shadows, or two things') the darkest one
// shows instead of them adding up. A second pass without color puts the stencil back (portals use it).
CVAR(Bool, gl_shadowstencil, true, 0)	// HC_DrawShadows switch; off = shadows sorted with other translucent things and overlaps add up
void HC_DrawShadows(HWDrawInfo *di, FRenderState &state, HWDrawList &list)
{
	if (!gl_shadowstencil || list.sorted) return;
	static TArray<HWSprite *> sh;	// render thread only
	sh.Clear();
	unsigned keep = 0;
	for (unsigned i = 0; i < list.drawitems.Size(); i++)
	{
		auto item = list.drawitems[i];
		if (item.rendertype == DrawType_SPRITE && list.sprites[item.index]->actor && list.sprites[item.index]->index == -1)	// shadows only (Process); model blobs are -2
		{
			sh.Push(list.sprites[item.index]);
			sh.Last()->hw_styleflags = STYLEHW_Normal;	// alpha test on: the sprite's clear pixels must not mark the stencil (a square cut in the next shadow, save shadowcut)
			continue;
		}
		list.drawitems[keep++] = item;
	}
	if (sh.Size() == 0) return;
	list.drawitems.Resize(keep);
	std::sort(&sh[0], &sh[0] + sh.Size(), [](HWSprite *a, HWSprite *b) { return a->trans > b->trans; });
	state.SetStencil(0, SOP_Increment, SF_DepthMaskOff);
	for (auto s : sh) s->DrawSprite(di, state, true);
	state.SetStencil(1, SOP_Decrement, SF_ColorMaskOff | SF_DepthMaskOff);
	for (auto s : sh) s->DrawSprite(di, state, true);
	state.SetStencil(0, SOP_Keep, SF_DepthMaskOff);
}

void HC_DrawOpaqueEffects(HWDrawInfo *di, FRenderState &state, HWDrawList &list)
{
	if (!gl_fxbatch || list.sorted) return;
	static TArray<HWSprite *> opaque, run;
	opaque.Clear();
	unsigned keep = 0;
	for (unsigned i = 0; i < list.drawitems.Size(); i++)
	{
		auto item = list.drawitems[i];
		if (item.rendertype == DrawType_SPRITE)
		{
			HWSprite *s = list.sprites[item.index];
			if (HC_EffectBatchable(s) && HC_EffectOpaque(s)) { opaque.Push(s); continue; }
		}
		list.drawitems[keep++] = item;
	}
	if (opaque.Size() == 0) return;
	list.drawitems.Resize(keep);
	std::sort(&opaque[0], &opaque[0] + opaque.Size(), [=](HWSprite *a, HWSprite *b) { return HC_EffectKey(di, a) < HC_EffectKey(di, b); });
	state.SetDepthMask(true);
	run.Clear();
	for (auto s : opaque)
	{
		if (run.Size() > 0 && HC_EffectKey(di, run[0]) != HC_EffectKey(di, s)) HC_FlushEffectRun(di, state, run, true);
		run.Push(s);
	}
	HC_FlushEffectRun(di, state, run, true);
	state.SetDepthMask(false);
}
