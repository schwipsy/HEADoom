/*
** hw_entrypoint.cpp
**
** manages the rendering of the player's view
**
**---------------------------------------------------------------------------
**
** Copyright 2004-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#include "gstrings.h"
#include "gi.h"
#include "g_splitscreen.h"
extern bool hw_SplitscreenActive;
extern float hw_SplitScale;
EXTERN_CVAR(Float, splitscreen_bigscale)
#include "a_dynlight.h"
#include "m_png.h"
#include "doomstat.h"
#include "r_data/r_interpolate.h"
#include "r_utility.h"
#include "d_player.h"
#include "i_time.h"
#include "c_dispatch.h"
#include "swrenderer/r_swscene.h"
#include "swrenderer/r_renderer.h"
#include "hw_dynlightdata.h"
#include "hw_clock.h"
#include "flatvertices.h"
#include "v_palette.h"
#include "d_main.h"
#include "g_cvars.h"
#include "v_draw.h"

#include "hw_lightbuffer.h"
#include "hw_bonebuffer.h"
#include "hw_cvars.h"
#include "hwrenderer/data/hw_viewpointbuffer.h"
#include "hwrenderer/scene/hw_fakeflat.h"
#include "hwrenderer/scene/hw_clipper.h"
#include "hwrenderer/scene/hw_portal.h"
#include "hw_vrmodes.h"

EXTERN_CVAR(Bool, cl_capfps)
extern bool NoInterpolateView;

static SWSceneDrawer *swdrawer;

void CleanSWDrawer()
{
	if (swdrawer) delete swdrawer;
	swdrawer = nullptr;
}

#include "g_levellocals.h"
#include "r_sky.h"
#include "p_setup.h"
#include "p_lnspec.h"
#include "texturemanager.h"
#include "a_dynlight.h"


FSplitViewState gSplitView;
EXTERN_CVAR(Int, vr_mode)
extern bool automapactive;
int G_GetLocalPlayers(int out[MAXPLAYERS]);

// Splitscreen: every view's camera, so one shared shadow map covers lights near any player.
static DVector3 gSplitCullPos[MAXPLAYERS];
static int gSplitCullCount = 0;

// Light occlusion culling (shadow-map slots only). Not based on what the renderer drew: flat and wall light data is cached, so
// "was it drawn this frame" is not a reliable signal (an earlier version relied on it and every light looked unseen after a while).
// Instead: how many sectors (hops across two-sided lines and portals, ignoring doors and heights) a light's sector is from the
// camera's sector. Beyond r_light_occlusion_hops it cannot be seen through the level layout, so it is left out of every light list
// (walls, flats, sprites) and gets no shadow slot. The test depends only on the camera's sector, never on the view angle. Lenient: default 8 hops, never within 400 units, recomputed at once when the
// camera changes sector and every second.
CVAR(Bool, r_light_occlusion, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Int, r_light_occlusion_hops, 8, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

static TArray<int> sOccHop;
static FLevelLocals* sOccLevel = nullptr;
static int sOccSector = -1, sOccHops = 0, sOccAge = 0;

static void OccRecompute(FLevelLocals* Level, sector_t* cam, int maxhops)
{
	sOccHop.Resize(Level->sectors.Size());
	for (unsigned i = 0; i < sOccHop.Size(); i++) sOccHop[i] = -1;
	TArray<sector_t*> queue;
	queue.Push(cam);
	sOccHop[cam->Index()] = 0;
	for (unsigned q = 0; q < queue.Size(); q++)
	{
		sector_t* sec = queue[q];
		const int d = sOccHop[sec->Index()];
		if (d >= maxhops) continue;
		auto add = [&](sector_t* o)
		{
			if (o && sOccHop[o->Index()] < 0) { sOccHop[o->Index()] = d + 1; queue.Push(o); }
		};
		for (unsigned i = 0; i < sec->Lines.Size(); i++)
		{
			line_t* ln = sec->Lines[i];
			add(ln->frontsector == sec ? ln->backsector : ln->frontsector);
			if (ln->isLinePortal())
			{
				line_t* dst = ln->getPortalDestination();
				if (dst) add(dst->frontsector);
			}
		}
		for (int p = 0; p < 2; p++)
		{
			FSectorPortal* sp = sec->GetPortal(p);
			if (sp) add(sp->mDestination);
		}
	}
}

// true: the light cannot be seen from the camera's sector (so it needs no shadow slot)
static bool sOccActive = false;

bool hw_SpotOccluded(sector_t* sec, const DVector3& pos, const DVector3& viewpos)
{
	if (!sOccActive) return false;
	if (!sec || (unsigned)sec->Index() >= sOccHop.Size()) return false;
	if (sOccHop[sec->Index()] >= 0) return false;
	return (pos - viewpos).LengthSquared() > 400. * 400.;
}

bool hw_LightOccluded(FDynamicLight* light, const DVector3& viewpos)
{
	return hw_SpotOccluded(light->Sector, light->Pos, viewpos);
}

// Called once per frame for the main view (before anything asks hw_LightOccluded).
static void UpdateOcclusion(FLevelLocals* Level, const DVector3& viewpos)
{
	sOccActive = false;
	if (!r_light_occlusion || gSplitView.active || Level->sectors.Size() == 0) return;
	sector_t* cs = Level->PointInSector(viewpos.XY());
	if (!cs) return;
	const int hops = clamp<int>(r_light_occlusion_hops, 2, 64);
	if (sOccLevel != Level || sOccSector != cs->Index() || sOccHops != hops || ++sOccAge >= 35 || sOccHop.Size() != Level->sectors.Size())
	{
		OccRecompute(Level, cs, hops);
		sOccLevel = Level; sOccSector = cs->Index(); sOccHops = hops; sOccAge = 0;
	}
	sOccActive = true;
}

// Console: how many dynamic lights the level has, how many are on, and how many the occlusion cull leaves out right now.
CCMD(lightcount)
{
	int all = 0, active = 0, occluded = 0;
	for (auto light = primaryLevel->lights; light; light = light->next)
	{
		all++;
		if (!light->IsActive()) continue;
		active++;
		if (hw_LightOccluded(light, hw_LightCullViewPos)) occluded++;
	}
	Printf("Dynamic lights: %d, active %d, occluded %d (r_light_occlusion %s), drawn at most %d\n", all, active, occluded, *r_light_occlusion ? "on" : "off", active - occluded);
}

void CollectLights(FLevelLocals* Level, const DVector3& viewpos)
{
	IShadowMap* sm = &screen->mShadowMap;
	int lightindex = 0;
	lstat_lightsall = lstat_lightsactive = 0;

	// Todo: this should go through the blockmap in a spiral pattern around the player so that closer lights are preferred.
	for (auto light = Level->lights; light; light = light->next)
	{
		IShadowMap::LightsProcessed++;
		lstat_lightsall++; if (light->IsActive()) lstat_lightsactive++;
		if (light->shadowmapped && light->IsActive() && lightindex < 1024 && [&] {
			if (hw_LightOccluded(light, viewpos)) return false;
			if (gSplitCullCount == 0) return !hw_LightShadowCulled(light, viewpos);
			for (int i = 0; i < gSplitCullCount; i++) if (!hw_LightShadowCulled(light, gSplitCullPos[i])) return true;
			return false; }())
		{
			IShadowMap::LightsShadowmapped++;

			light->mShadowmapIndex = lightindex;
			sm->SetLight(lightindex, (float)light->X(), (float)light->Y(), (float)light->Z(), light->GetRadius());
			lightindex++;
		}
		else
		{
			light->mShadowmapIndex = 1024;
		}

	}

	for (; lightindex < 1024; lightindex++)
	{
		sm->SetLight(lightindex, 0, 0, 0, 0);
	}
}


//-----------------------------------------------------------------------------
//
// Renders one viewpoint in a scene
//
//-----------------------------------------------------------------------------

sector_t* RenderViewpoint(FRenderViewpoint& mainvp, AActor* camera, IntRect* bounds, float fov, float ratio, float fovratio, bool mainview, bool toscreen)
{
	auto& RenderState = *screen->RenderState();

	R_SetupFrame(mainvp, r_viewwindow, camera);
	if (mainview)
	{
		hw_LightCullViewPos = mainvp.Pos;
		UpdateOcclusion(camera->Level, mainvp.Pos);
	}

	// Splitscreen views share the shadow map built for the first view (it covers every camera).
	if (gSplitView.active && gSplitView.index > 0) {}
	else if (mainview && toscreen && !(camera->Level->flags3 & LEVEL3_NOSHADOWMAP) && camera->Level->HasDynamicLights && gl_light_shadowmap && screen->allowSSBO() && (screen->hwcaps & RFL_SHADER_STORAGE_BUFFER))
	{
		screen->SetAABBTree(camera->Level->aabbTree);
		const DVector3 viewpos = mainvp.Pos;
		screen->mShadowMap.SetCollectLights([=] {
			CollectLights(camera->Level, viewpos);
		});
		screen->UpdateShadowMap();
	}
	else
	{
		// null all references to the level if we do not need a shadowmap. This will shortcut all internal calculations without further checks.
		screen->SetAABBTree(nullptr);
		screen->mShadowMap.SetCollectLights(nullptr);
	}

	screen->SetLevelMesh(camera->Level->levelMesh);

	// Update the attenuation flag of all light defaults for each viewpoint.
	// This function will only do something if the setting differs.
	FLightDefaults::SetAttenuationForLevel(!!(camera->Level->flags3 & LEVEL3_ATTENUATE));

	// Render (potentially) multiple views for stereo 3d
	// Fixme. The view offsetting should be done with a static table and not require setup of the entire render state for the mode.
	auto vrmode = VRMode::GetVRMode(mainview && toscreen);
	const int eyeCount = vrmode->mEyeCount;
	screen->FirstEye();
	for (int eye_ix = 0; eye_ix < eyeCount; ++eye_ix)
	{
		const auto& eye = vrmode->mEyes[eye_ix];
		screen->SetViewportRects(bounds);
		if (mainview && toscreen && bounds == nullptr && eyeCount == 1)
			screen->ApplySceneScale(); // undone by the backend when it copies the scene into post-processing

		if (gSplitView.active && mainview && toscreen)
		{
			// Splitscreen: draw this player's view into its part of the scene buffer.
			IntRect r = gSplitView.rect;
			if (screen->mSceneScaled)
			{
				r.left = (int)(r.left * screen->mSceneScaleX);
				r.top = (int)(r.top * screen->mSceneScaleY);
				r.width = max(1, (int)(r.width * screen->mSceneScaleX));
				r.height = max(1, (int)(r.height * screen->mSceneScaleY));
			}
			screen->mSceneViewport = r;
		}

		if (mainview) // Bind the scene frame buffer and turn on draw buffers used by ssao
		{
			bool useSSAO = (gl_ssao != 0);
			screen->SetSceneRenderTarget(useSSAO);
			RenderState.SetPassType(useSSAO ? GBUFFER_PASS : NORMAL_PASS);
			RenderState.EnableDrawBuffers(RenderState.GetPassDrawBufferCount(), true);
		}

		auto di = HWDrawInfo::StartDrawInfo(mainvp.ViewLevel, nullptr, mainvp, nullptr);
		auto& vp = di->Viewpoint;

		di->Set3DViewport(RenderState);
		di->SetViewArea();
		auto cm = di->SetFullbrightFlags(mainview ? vp.camera->player : nullptr);
		float flash = 1.f;

		// Only used by the GLES2 renderer
		RenderState.SetSpecialColormap(cm, flash);

		di->Viewpoint.FieldOfView = DAngle::fromDeg(fov);	// Set the real FOV for the current scene (it's not necessarily the same as the global setting in r_viewpoint)

		// Stereo mode specific perspective projection
		float inv_iso_dist = 1.0f;
		bool iso_ortho = (camera->ViewPos != NULL) && (camera->ViewPos->Flags & VPSF_ORTHOGRAPHIC);
		if (iso_ortho && (camera->ViewPos->Offset.Length() > 0)) inv_iso_dist = 1.0/camera->ViewPos->Offset.Length();
		di->VPUniforms.mProjectionMatrix = eye.GetProjection(fov, ratio, fovratio * inv_iso_dist, iso_ortho);
		di->ProjectionMatrix2 = eye.GetProjection(fov, ratio, fovratio, false); // Regular ol' perspective projection matrix

		// Stereo mode specific viewpoint adjustment
		vp.Pos += eye.GetViewShift(vp.HWAngles.Yaw.Degrees());
		di->SetupView(RenderState, vp.Pos.X, vp.Pos.Y, vp.Pos.Z, false, false);

		di->ProcessScene(toscreen);

		if (mainview)
		{
			PostProcess.Clock();
			if (toscreen) di->EndDrawScene(mainvp.sector, RenderState); // do not call this for camera textures.

			if (RenderState.GetPassType() == GBUFFER_PASS) // Turn off ssao draw buffers
			{
				RenderState.SetPassType(NORMAL_PASS);
				RenderState.EnableDrawBuffers(1);
			}

			if (gSplitView.active && toscreen)
			{
				// Splitscreen: draw this view's weapon now, inside its own part of the screen,
				// and post-process all views together after the last one.
				const IntRect& r = screen->mSceneViewport;
				const float sx = screen->mSceneScaled ? screen->mSceneScaleX : 1.f;
				const float sy = screen->mSceneScaled ? screen->mSceneScaleY : 1.f;
				RenderState.SetViewport(0, 0, (int)(screen->GetWidth() * sx), (int)(screen->GetHeight() * sy));
				RenderState.SetScissor(r.left, r.top, r.width, r.height);
				di->DrawEndScene2D(mainvp.sector, RenderState);
				if (gSplitView.index == gSplitView.count - 1)
					screen->PostProcessScene(false, cm, flash, []() {});
			}
			else
			{
				screen->PostProcessScene(false, cm, flash, [&]() { di->DrawEndScene2D(mainvp.sector, RenderState); });
			}
			PostProcess.Unclock();
		}
		// Reset colormap so 2D drawing isn't affected
		RenderState.SetSpecialColormap(CM_DEFAULT, 1);

		di->EndDrawInfo();
		if (eyeCount - eye_ix > 1)
			screen->NextEye(eyeCount);
	}

	return mainvp.sector;
}

void DoWriteSavePic(FileWriter* file, ESSType ssformat, uint8_t* scr, int width, int height, sector_t* viewsector, bool upsidedown)
{
	PalEntry palette[256];
	PalEntry modulateColor;
	auto blend = V_CalcBlend(viewsector, &modulateColor);
	int pixelsize = 1;
	// Apply the screen blend, because the renderer does not provide this.
	if (ssformat == SS_RGB)
	{
		int numbytes = width * height * 3;
		pixelsize = 3;
		if (modulateColor != 0xffffffff)
		{
			float r = modulateColor.r / 255.f;
			float g = modulateColor.g / 255.f;
			float b = modulateColor.b / 255.f;
			for (int i = 0; i < numbytes; i += 3)
			{
				scr[i] = uint8_t(scr[i] * r);
				scr[i + 1] = uint8_t(scr[i + 1] * g);
				scr[i + 2] = uint8_t(scr[i + 2] * b);
			}
		}
		float iblendfac = 1.f - blend.W;
		blend.X *= blend.W;
		blend.Y *= blend.W;
		blend.Z *= blend.W;
		for (int i = 0; i < numbytes; i += 3)
		{
			scr[i] = uint8_t(scr[i] * iblendfac + blend.X);
			scr[i + 1] = uint8_t(scr[i + 1] * iblendfac + blend.Y);
			scr[i + 2] = uint8_t(scr[i + 2] * iblendfac + blend.Z);
		}
	}
	else
	{
		// Apply the screen blend to the palette. The colormap related parts get skipped here because these are already part of the image.
		DoBlending(GPalette.BaseColors, palette, 256, uint8_t(blend.X), uint8_t(blend.Y), uint8_t(blend.Z), uint8_t(blend.W * 255));
	}

	int pitch = width * pixelsize;
	if (upsidedown)
	{
		scr += ((height - 1) * width * pixelsize);
		pitch *= -1;
	}

	M_CreatePNG(file, scr, ssformat == SS_PAL ? palette : nullptr, ssformat, width, height, pitch, vid_gamma);
}

//===========================================================================
//
// Render the view to a savegame picture
//
//===========================================================================

void WriteSavePic(player_t* player, FileWriter* file, int width, int height)
{
	if (!V_IsHardwareRenderer())
	{
		SWRenderer->WriteSavePic(player, file, width, height);
	}
	else
	{
		IntRect bounds;
		bounds.left = 0;
		bounds.top = 0;
		bounds.width = width;
		bounds.height = height;
		auto& RenderState = *screen->RenderState();

		// we must be sure the GPU finished reading from the buffer before we fill it with new data.
		screen->WaitForCommands(false);

		// Switch to render buffers dimensioned for the savepic
		screen->SetSaveBuffers(true);
		screen->ImageTransitionScene(true);

		hw_postprocess.SetTonemapMode(level.info ? level.info->tonemap : ETonemapMode::None);
		hw_ClearFakeFlat();
		screen->mVertexData->Reset();
		RenderState.SetVertexBuffer(screen->mVertexData);
		screen->mLights->Clear();
		screen->mBones->Clear();
		screen->mViewpoints->Clear();

		// This shouldn't overwrite the global viewpoint even for a short time.
		FRenderViewpoint savevp;
		sector_t* viewsector = RenderViewpoint(savevp, players[consoleplayer].camera, &bounds, r_viewpoint.FieldOfView.Degrees(), 1.6f, 1.6f, true, false);
		RenderState.EnableStencil(false);
		RenderState.SetNoSoftLightLevel();

		TArray<uint8_t> scr(width * height * 3, true);
		screen->CopyScreenToBuffer(width, height, scr.Data());

		DoWriteSavePic(file, SS_RGB, scr.Data(), width, height, viewsector, screen->FlipSavePic());

		// Switch back the screen render buffers
		screen->SetViewportRects(nullptr);
		screen->SetSaveBuffers(false);
	}
}

//===========================================================================
//
// Renders the main view
//
//===========================================================================

static void CheckTimer(FRenderState &state, uint64_t ShaderStartTime)
{
	// if firstFrame is not yet initialized, initialize it to current time
	// if we're going to overflow a float (after ~4.6 hours, or 24 bits), re-init to regain precision
	if ((state.firstFrame == 0) || (screen->FrameTime - state.firstFrame >= 1 << 24) || ShaderStartTime >= state.firstFrame)
		state.firstFrame = screen->FrameTime - 1;
}


//===========================================================================
//
// Splitscreen: renders every local player's view into its part of the screen.
// 2 players: top and bottom halves. 3: two on top, one centred below.
// 4: four equal quarters.
//
//===========================================================================

void G_GetSplitViewRect(int index, int count, int& x, int& y, int& w, int& h)
{
	const int W = screen->GetWidth(), H = screen->GetHeight();
	const int hw = W / 2, hh = H / 2;
	switch (count)
	{
	case 2:  x = 0; y = index * hh; w = W; h = hh; break;
	case 3:  if (index < 2) { x = index * hw; y = 0; } else { x = W / 4; y = hh; } w = hw; h = hh; break;
	default: x = (index & 1) * hw; y = (index >> 1) * hh; w = hw; h = hh; break;
	}
}

extern int LocalRenderPlayer;

static sector_t* RenderSplitViews(const int* locals, int count)
{
	static FRenderViewpoint splitvp[MAXPLAYERS];

	const int saved_w = viewwidth, saved_h = viewheight, saved_x = viewwindowx, saved_y = viewwindowy;
	const float saved_ratio = r_viewwindow.WidescreenRatio;
	sector_t* result = nullptr;
	gSplitFrame.count = 0;
	hw_SplitscreenActive = true;
	hw_SplitScale = count >= 3 ? clamp<float>(splitscreen_bigscale, 0.25f, 1.f) : 1.f;
	gSplitCullCount = 0;
	for (int v = 0; v < count && v < SPLITSCREEN_MAXVIEWS; v++)
		if (players[locals[v]].camera) gSplitCullPos[gSplitCullCount++] = players[locals[v]].camera->Pos();

	for (int v = 0; v < count && v < SPLITSCREEN_MAXVIEWS; v++)
	{
		player_t* p = &players[locals[v]];
		if (p->camera == nullptr)
			continue;

		int x, y, w, h;
		G_GetSplitViewRect(v, count, x, y, w, h);

		// The weapon and other per-view 2D code reads these globals (top-down screen coordinates).
		viewwindowx = x; viewwindowy = y; viewwidth = w; viewheight = h;
		const float ratio = w / (float)h;
		r_viewwindow.WidescreenRatio = ratio;
		const float fovratio = ratio >= 1.3f ? 1.333333f : ratio;

		gSplitView.active = true;
		gSplitView.index = v;
		gSplitView.count = count;
		gSplitView.rect = { x, screen->GetHeight() - (y + h), w, h };

		FRenderViewpoint& vp = v == 0 ? r_viewpoint : splitvp[v];
		if (v != 0) vp.TicFrac = r_viewpoint.TicFrac;
		// Each view uses its own camera's FOV, so one player's zoom does not affect the others.
		const double viewfov = clamp(p->camera->GetFOV(r_viewpoint.TicFrac), 5., 170.);
		LocalRenderPlayer = locals[v];	// items this player picked up locally are hidden in this view only
		sector_t* sec = RenderViewpoint(vp, p->camera, NULL, viewfov, ratio, fovratio, true, true);
		if (v == 0) result = sec;

		const int n = gSplitFrame.count++;
		gSplitFrame.player[n] = locals[v];
		gSplitFrame.sector[n] = sec;
		gSplitFrame.viewpoint[n] = &vp;
		gSplitFrame.x[n] = x; gSplitFrame.y[n] = y; gSplitFrame.w[n] = w; gSplitFrame.h[n] = h;
	}

	gSplitView.active = false;
	LocalRenderPlayer = -1;
	gSplitCullCount = 0;
	viewwidth = saved_w; viewheight = saved_h; viewwindowx = saved_x; viewwindowy = saved_y;
	r_viewwindow.WidescreenRatio = saved_ratio;
	return result;
}



void hw_SetupSplitLighting();

// HEADoom: hc_sectordarken N renders every sector N light levels darker, except sectors with a sky ceiling
// (exteriors). Applied to the sectors for this frame only and put back after it: saves, light effects and
// gameplay never see it.
CVAR(Int, hc_sectordarken, 0, CVAR_ARCHIVE)
struct HC_SectorDarken
{
	TArray<short> saved;
	FLevelLocals *Level = nullptr;
	HC_SectorDarken()
	{
		const int d = clamp<int>(hc_sectordarken, 0, 255);
		if (d == 0 || !level.sectors.Size()) return;
		Level = &level;
		saved.Resize(Level->sectors.Size());
		for (unsigned i = 0; i < Level->sectors.Size(); i++)
		{
			auto &sec = Level->sectors[i];
			saved[i] = sec.lightlevel;
			if (sec.GetTexture(sector_t::ceiling) != skyflatnum) sec.lightlevel = (short)max(0, sec.lightlevel - d);
		}
	}
	~HC_SectorDarken()
	{
		if (Level) for (unsigned i = 0; i < saved.Size(); i++) Level->sectors[i].lightlevel = saved[i];
	}
};

CVAR(Bool, hc_texturelight, true, CVAR_ARCHIVE)
CVAR(Float, hc_texturelight_strength, 1.f, CVAR_ARCHIVE)
CVAR(Float, hc_texturelight_color, .6f, CVAR_ARCHIVE)
CVAR(Float, hc_sectortint, .25f, CVAR_ARCHIVE)
CVAR(Bool, hc_lightbleed, true, CVAR_ARCHIVE)
CVAR(Float, hc_lightbleed_strength, 1.f, CVAR_ARCHIVE)
CVAR(Bool, hc_daylightspill, true, CVAR_ARCHIVE)
CVAR(Float, hc_daylightspill_strength, 1.f, CVAR_ARCHIVE)
CVAR(Float, hc_light_min_width, 24.f, CVAR_ARCHIVE)
CVAR(Float, hc_light_min_height, 24.f, CVAR_ARCHIVE)

CVAR(Float, hc_autoglow_strength, 1.25f, CVAR_ARCHIVE)
CVAR(Float, hc_autoglow_height, 64.f, CVAR_ARCHIVE)
CVAR(Bool, hc_autoskyglow, true, CVAR_ARCHIVE)
CVAR(Float, hc_autowallshade, .20f, CVAR_ARCHIVE)
CVAR(Float, hc_autofade, .20f, CVAR_ARCHIVE)
CVAR(Float, hc_autospritetint, .35f, CVAR_ARCHIVE)
CVAR(Float, hc_autofloortint, .30f, CVAR_ARCHIVE)
CVAR(Float, hc_autofloorbounce, .35f, CVAR_ARCHIVE)
CVAR(Float, hc_autolowdark, 30.f, CVAR_ARCHIVE)
CVAR(Float, hc_autolowdark_height, 96.f, CVAR_ARCHIVE)
CVAR(Bool, hc_autolowdark_wallsonly, true, CVAR_ARCHIVE)
CVAR(Float, hc_autowall_strength, 1.f, CVAR_ARCHIVE)
CVAR(Bool, hc_autowall_direction, true, CVAR_ARCHIVE)
CVAR(Bool, hc_autowall_tiers, true, CVAR_ARCHIVE)
CVAR(Float, hc_autowall_cap_bright, 32.f, CVAR_ARCHIVE)
CVAR(Float, hc_autowall_cap_dark, 40.f, CVAR_ARCHIVE)
CVAR(Float, hc_autotint_strength, 1.f, CVAR_ARCHIVE)
CVAR(Bool, hc_autotint_liquid, true, CVAR_ARCHIVE)
CVAR(Bool, hc_autotint_grime, true, CVAR_ARCHIVE)
CVAR(Float, hc_autosmallfloor, 8.f, CVAR_ARCHIVE)
CVAR(Float, hc_autostep, 1.f, CVAR_ARCHIVE)
CVAR(Float, hc_autooverhang, 16.f, CVAR_ARCHIVE)
// Bump faces turned from the light on generated normals: 0 full shadow, 1 as bright as the flat surface.
CVAR(Float, hc_autonormal_shadowlift, .5f, CVAR_ARCHIVE)
// Light levels taken off the space under solid 3D floors (their control sector's light, which the renderer uses there).
CVAR(Float, hc_auto3dfloor_dark, 24.f, CVAR_ARCHIVE)
CVAR(Float, hc_autosun, 12.f, CVAR_ARCHIVE)
CVAR(Float, hc_autoskytint, .15f, CVAR_ARCHIVE)
CVAR(Float, hc_autosun_color, .35f, CVAR_ARCHIVE)
CVAR(Float, hc_normalsun, .3f, CVAR_ARCHIVE)
CVAR(Bool, hc_autolighting, true, CVAR_ARCHIVE)	// master switch: every map-load auto light/tint effect and the normal-map sun

// Direction toward the sun (map space, unit), the way the sprite/model shadows point away from it: CVARINFO
// hc_shadows_skyangle/_skypitch (indoor: hc_shadows_angle/_pitch), MAPINFO hc_skyshadowangle etc. override per map.
DVector3 HC_SunDirection(FLevelLocals *Level, bool sky)
{
	static FBaseCVar *cv[4];
	static const char *names[4] = { "hc_shadows_angle", "hc_shadows_pitch", "hc_shadows_skyangle", "hc_shadows_skypitch" };
	static const float defs[4] = { 45, 40, 135, 40 };
	float v[2];
	for (int i = 0; i < 2; i++)
	{
		const int k = (sky ? 2 : 0) + i;
		if (!cv[k]) cv[k] = FindCVar(names[k], nullptr);
		v[i] = cv[k] ? cv[k]->GetGenericRep(CVAR_Float).Float : defs[k];
		const float *mi = Level && Level->info ? Level->info->hcShadow : nullptr;
		if (mi && !std::isnan(mi[k])) v[i] = mi[k];
	}
	const double a = v[0] * (M_PI / 180), pt = clamp(v[1], 5.f, 90.f) * (M_PI / 180);
	return DVector3(-cos(a) * cos(pt), -sin(a) * cos(pt), sin(pt));
}

int GetAverageColor(int index);
int GetHighlightColor(int index);
FTextureID GetSkyTexture(sector_t *sector, int plane, int second);

// Outdoor sectors (sky ceiling or Sector_Outside), snapshotted at map load: the normal-map sun uses the sky shadow
// direction on their walls and flats, the indoor shadow direction everywhere else.
static bool HC_IsSkySector(const sector_t &sector)
{
	const auto ceiling = sector.GetTexture(sector_t::ceiling);
	const auto *ceilingTexture = TexMan.GetGameTexture(ceiling);
	const char *ceilingName = ceilingTexture ? ceilingTexture->GetName().GetChars() : "";
	return ceiling == skyflatnum || !stricmp(ceilingName, "F_SKY") || !stricmp(ceilingName, "F_SKY1") || !stricmp(ceilingName, "F_SKY2")
		|| (sector.special & 0xff) == Sector_Outside;
}
static TArray<uint8_t> hcOutdoor;
static FLevelLocals *hcOutdoorLevel;
// Normal-map relief flags for a wall or flat in this sector: sky direction outdoors (sky ceiling or Sector_Outside),
// none indoors (hc_normalsun is outdoor-only).
bool HC_OutdoorSector(const sector_t *sector);
int HC_ReliefFlags(const sector_t *sector)
{
	return HC_OutdoorSector(sector) ? 0x400000 : 0x800000;
}

bool HC_OutdoorSector(const sector_t *sector)
{
	if (!sector) return false;
	const unsigned i = sector->Index();
	if (sector->Level == hcOutdoorLevel && i < hcOutdoor.Size()) return hcOutdoor[i];
	return sector->GetTexture(sector_t::ceiling) == skyflatnum;
}

static bool HC_CanTintSector(const sector_t &sector)
{
	const auto color = sector.Colormap.LightColor;
	return !(sector.HCAuthoredLighting & sector_t::HC_LightColor) && color.isWhite() && !color.a;
}

static bool HC_CanFadeSector(const sector_t &sector)
{
	const auto color = sector.Colormap.FadeColor;
	return !(sector.HCAuthoredLighting & sector_t::HC_Fade) && color.isBlack() && !color.a;
}

void HC_BakeSectorLighting(FLevelLocals *Level, const TArray<int> &lineMap)
{
	const auto bakeStart = I_nsTime();
	hcOutdoorLevel = Level;
	hcOutdoor.Resize(Level->sectors.Size());
	for (auto &sector : Level->sectors) hcOutdoor[sector.Index()] = HC_IsSkySector(sector);
	// 3D floor control sectors are not rooms: the renderer copies their light and color onto the space under the
	// 3D floor in every sector that uses them, so anything baked into them lands on what is below it.
	TArray<bool> controlSector(Level->sectors.Size(), true);
	for (auto &b : controlSector) b = false;
	for (auto &sector : Level->sectors)
		for (const auto *rover : sector.e->XFloor.ffloors)
			if (rover->model) controlSector[rover->model->Index()] = true;
	if (!hc_autolighting)
	{
		Printf(GStrings.GetString("HC_AUTO_LIGHT_COUNTS"), Level->MapName.GetChars(), 0, 0, 0, 0.0);
		return;
	}
	auto &sectors = Level->AutoSectorLights;
	sectors.Clear();
	// Under a solid 3D floor the renderer uses the control sector's light: darken it once per control sector.
	if (const int under = int(lroundf(clamp(float(hc_auto3dfloor_dark), 0.f, 128.f))))
	{
		TArray<bool> shaded(Level->sectors.Size(), true);
		for (auto &b : shaded) b = false;
		for (auto &sector : Level->sectors)
			for (const auto *rover : sector.e->XFloor.ffloors)
				if (rover->model && (rover->flags & FF_EXISTS) && (rover->flags & FF_SOLID) && !(rover->flags & FF_NOSHADE)
					&& rover->toplightlevel == &rover->model->lightlevel && !shaded[rover->model->Index()])
				{
					shaded[rover->model->Index()] = true;
					sectors.Push(HCAutoSectorLight{unsigned(rover->model->Index()), int16_t(-under), 0,
						PalEntry(255, 255, 255, 255), PalEntry(0u), 0, 0});
				}
	}
	const float texture = hc_texturelight ? clamp(float(hc_texturelight_strength), 0.f, 10.f) : 0.f;
	const float bleed = hc_lightbleed ? clamp(float(hc_lightbleed_strength), 0.f, 10.f) : 0.f;
	const float daylight = hc_daylightspill ? clamp(float(hc_daylightspill_strength), 0.f, 10.f) : 0.f;
	const float emissionTint = texture ? clamp(float(hc_texturelight_color), 0.f, 1.f) : 0.f;
	const float ambientTint = clamp(float(hc_sectortint), 0.f, 1.f);
	const float glow = clamp(float(hc_autoglow_strength), 0.f, 2.f);
	const float glowHeight = clamp(float(hc_autoglow_height), 0.f, 256.f);
	const bool skyGlow = hc_autoskyglow;
	const float shade = clamp(float(hc_autowallshade), 0.f, 1.f);
	const float fade = clamp(float(hc_autofade), 0.f, 1.f);
	const float spriteTint = clamp(float(hc_autospritetint), 0.f, 1.f);
	const float floorTint = clamp(float(hc_autofloortint), 0.f, 1.f);
	const float bounce = clamp(float(hc_autofloorbounce), 0.f, 1.f);
	const float lowDark = clamp(float(hc_autolowdark), 0.f, 64.f);
	const double lowHeight = clamp(double(hc_autolowdark_height), 16., 256.);
	const bool corridorWalls = lowDark && hc_autolowdark_wallsonly;
	const float wallFx = clamp(float(hc_autowall_strength), 0.f, 3.f);
	const bool wallDir = wallFx && hc_autowall_direction, wallTiers = wallFx && hc_autowall_tiers;
	const float tintFx = clamp(float(hc_autotint_strength), 0.f, 3.f);
	const bool tintLiquid = tintFx && hc_autotint_liquid, tintGrime = tintFx && hc_autotint_grime;
	const float smallFloor = clamp(float(hc_autosmallfloor), 0.f, 64.f), stepFx = clamp(float(hc_autostep), 0.f, 3.f),
		overhangDark = clamp(float(hc_autooverhang), 0.f, 64.f), sunLift = clamp(float(hc_autosun), 0.f, 64.f),
		skyTint = clamp(float(hc_autoskytint), 0.f, 1.f), sunColor = clamp(float(hc_autosun_color), 0.f, 1.f);
	const DVector3 sunDir = HC_SunDirection(Level, true);
	if (!(wallDir || wallTiers || tintLiquid || tintGrime || smallFloor || stepFx || overhangDark || sunLift || skyTint || sunColor) && !(texture || bleed || daylight || ambientTint || (glow && glowHeight) || skyGlow
		|| shade || fade || spriteTint || floorTint || bounce || lowDark))
	{
		Printf(GStrings.GetString("HC_AUTO_LIGHT_COUNTS"), Level->MapName.GetChars(), 0, 0, 0, 0.0);
		return;
	}

	// Authored light stays in the map. Every boundary reads the same load-time snapshot.
	struct Sample
	{
		DVector2 Center;
		double Area;
		float Texture, Bleed, Daylight;
		FVector3 Ambient, Emission, BleedColor;
		int Light;
		bool Eligible, Sky, Static, ColorAllowed;
	};
	TArray<Sample> samples;
	samples.Resize(Level->sectors.Size());

	// Mean luminance of opaque pixels and coverage of the allowlisted brightmaps.
	// Measure source textures and fixture patches in TEXTURES.Light with their masks in Gldefs.Vol.
	struct Material { const char *Name; float Luminance, Emissive; };
	static constexpr Material materials[] = {
		{"LTMB1", .528f, .114f}, {"LTMT1", .666f, .585f},
		{"LTMT2", .617f, .585f}, {"LTSC10", .340f, .185f},
		{"MARB1", .850f, 0.f}, {"MARB2", .830f, 0.f},
		{"MARB7", .920f, 0.f}, {"MARB8", .926f, 0.f}, {"MARB9", .894f, 0.f},
		{"WALWHI3", .708f, 0.f}, {"FLR_TX71", .748f, 0.f},
		{"BRK_G119", .720f, 0.f}, {"TEWAL2", .735f, 0.f},
		{"JAP_DR1", .828f, 0.f}, {"JAP_DR4", .832f, 0.f},
		{"CNMT2_2", .676f, 0.f}, {"PLST36", .683f, 0.f}, {"PLST46", .688f, 0.f}
	};
	TMap<FTextureID, float> materialLift;
	TMap<FTextureID, bool> lampWalls;	// allowlisted fixtures with a brightmap
	if (texture)
	{
		for (const auto &material : materials)
		{
			auto id = TexMan.CheckForTexture(material.Name, ETextureType::Any);
			if (id.isValid())
				materialLift[id] = 16.f + material.Emissive * 48.f + max(0.f, material.Luminance - .65f) * 48.f;
			if (id.isValid() && material.Emissive > 0.f) lampWalls[id] = true;
		}
	}
	const auto lift = [&](FTextureID id)
	{
		const float *value = materialLift.CheckKey(id);
		return value ? *value : 0.f;
	};

	const FVector3 white(1, 1, 1);
	const auto hue = [&](FTextureID id)
	{
		const PalEntry rgb = GetAverageColor(id.GetIndex());
		const int peak = max(int(rgb.r), max(int(rgb.g), int(rgb.b)));
		return peak ? FVector3(rgb.r, rgb.g, rgb.b) / float(peak) : white;
	};
	const auto sectorColor = [&](const Sample &sample)
	{
		const float local = sample.Light + sample.Texture + sample.Daylight;
		const float total = local + sample.Bleed;
		return total > 0.f
			? (sample.Ambient * (sample.Light + sample.Daylight) + sample.Emission * sample.Texture
				+ sample.BleedColor * sample.Bleed) / total : sample.Ambient;
	};

	for (auto &sector : Level->sectors)
	{
		auto &sample = samples[sector.Index()];
		sample = {};
		sample.Light = sector.lightlevel;
		sample.Ambient = sample.Emission = sample.BleedColor = white;
		const auto authored = sector.Colormap.LightColor;
		sample.Ambient = sample.Emission = FVector3(authored.r, authored.g, authored.b) / 255.f;
		sample.ColorAllowed = HC_CanTintSector(sector);
		const auto ceiling = sector.GetTexture(sector_t::ceiling);
		sample.Sky = hcOutdoor[sector.Index()];
		// Rooms holding 3D floors are tagged for them: that tag alone does not make the room change at run time.
		const bool has3D = sector.e->XFloor.ffloors.Size() > 0;
		sample.Static = (has3D || !Level->SectorHasTags(&sector)) && (!sector.special || (sector.special & 0xff) == Sector_Outside)
			&& !sector.floordata && !sector.ceilingdata && !sector.lightingdata
			&& !sector.heightsec && !sector.HasLightmaps
			&& !sector.Portals[sector_t::floor] && sector.Portals[sector_t::ceiling] < 2
			&& (ceiling != skyflatnum || !sector.GetPortal(sector_t::ceiling)->mSkybox)
			&& !controlSector[sector.Index()];
		for (auto *line : sector.Lines)
		{
			if (!sample.Static) break;
			if (line->backsector != &sector || line->args[0] != 0) continue;
			switch (line->special)
			{
			case Door_Close: case Door_Open: case Door_Raise: case Door_LockedRaise:
			case Door_Animated: case Door_AnimatedClose: case Door_CloseWaitOpen:
			case Door_WaitRaise: case Door_WaitClose: case Generic_Door:
				sample.Static = false;
				break;
			}
		}
		sample.Eligible = sample.Static
			&& !GetUDMFInt(Level, UDMF_Sector, sector.Index(), "user_hc_nolighting");
		if (!sample.Eligible || !sector.Lines.Size()) continue;

		const auto origin = sector.Lines[0]->v1->fPos();
		for (auto *line : sector.Lines)
		{
			const auto *other = line->frontsector == &sector ? line->backsector : line->frontsector;
			if (other == &sector) continue;
			const auto a = line->v1->fPos() - origin;
			const auto b = line->v2->fPos() - origin;
			const double cross = (a.X * b.Y - a.Y * b.X) * (line->frontsector == &sector ? 1 : -1);
			sample.Area += cross;
			sample.Center += (a + b) * cross;
		}
		sample.Center = origin + (sample.Area ? sample.Center / (3 * sample.Area) : DVector2(0, 0));
		sample.Area = abs(sample.Area) * .5;
		if (!texture && !(ambientTint && sample.ColorAllowed)) continue;

		const bool tintSector = ambientTint && sample.ColorAllowed;
		FVector3 colorSum(0, 0, 0);
		float colorWeight = 0.f;
		const auto addColor = [&](FTextureID id, float weight)
		{
			if (tintSector && id.isValid() && id != skyflatnum)
			{
				colorSum += hue(id) * weight;
				colorWeight += weight;
			}
		};
		float wall = 0.f;
		FTextureID wallTexture;
		for (auto *line : sector.Lines)
		{
			const int face = line->frontsector == &sector ? 0 : 1;
			const auto *side = line->sidedef[face];
			const auto *other = line->sidedef[1 - face];
			if (!side || (side->Flags & WALLF_POLYOBJ)) continue;
			const auto point = (line->v1->fPos() + line->v2->fPos()) * .5;
			auto strongest = side->GetTexture(side_t::mid);
			float surface = lift(strongest);
			const float width = float(min(1., line->Delta().Length() / 64.));
			addColor(strongest, width);
			const auto consider = [&](FTextureID id)
			{
				addColor(id, width);
				const float value = lift(id);
				if (value > surface)
				{
					surface = value;
					strongest = id;
				}
			};
			if (other && other->sector != &sector)
			{
				if (!(sample.Sky && other->sector->GetTexture(sector_t::ceiling) == skyflatnum)
					&& sector.ceilingplane.ZatPoint(point) > other->sector->ceilingplane.ZatPoint(point))
					consider(side->GetTexture(side_t::top));
				if (sector.floorplane.ZatPoint(point) < other->sector->floorplane.ZatPoint(point))
					consider(side->GetTexture(side_t::bottom));
			}
			if (surface * width > wall)
			{
				wall = surface * width;
				wallTexture = strongest;
			}
		}
		const auto floor = sector.GetTexture(sector_t::floor);
		// Give the walls one vote and each flat one vote, independently of line count.
		if (colorWeight > 0.f)
		{
			colorSum /= colorWeight;
			colorWeight = 1.f;
		}
		addColor(floor, 1.f);
		addColor(ceiling, 1.f);
		if (colorWeight > 0.f)
			sample.Ambient = white + (colorSum / colorWeight - white) * ambientTint;

		const float floorLift = lift(floor) * .8f;
		const float ceilingLift = lift(ceiling);
		const float material = floorLift + ceilingLift + wall;
		if (material > 0.f)
		{
			sample.Texture = clamp(material, 16.f, 48.f) * (2.f * texture / (1.f + texture));
			if (emissionTint && sample.ColorAllowed)
			{
				FVector3 emitted(0, 0, 0);
				if (floorLift) emitted += hue(floor) * floorLift;
				if (ceilingLift) emitted += hue(ceiling) * ceilingLift;
				if (wall) emitted += hue(wallTexture) * wall;
				sample.Emission = sample.Ambient
					+ (emitted / material - sample.Ambient) * emissionTint;
			}
			else sample.Emission = sample.Ambient;
		}
	}

	const double minWidth = clamp(double(hc_light_min_width), 1., 256.);
	const double minHeight = clamp(double(hc_light_min_height), 1., 256.);
	struct Opening { unsigned Room, Donor, Side; float Transmission, Daylight; };
	TArray<Opening> openings;
	const float bleedScale = .98f * bleed / (.7f + bleed);
	if (bleed || daylight)
	{
		for (auto &line : Level->lines)
		{
			auto *front = line.frontsector;
			auto *back = line.backsector;
			if (!front || !back || front == back || !line.sidedef[0] || !line.sidedef[1]
				|| line.special || line.portalindex < Level->linePortals.Size()
				|| (line.flags & (ML_SECRET | ML_BLOCKEVERYTHING | ML_BLOCKSIGHT))) continue;
			const auto &first = samples[front->Index()];
			const auto &second = samples[back->Index()];
			if ((!first.Eligible && !second.Eligible) || !first.Static || !second.Static) continue;
			const auto *a = line.sidedef[0];
			const auto *b = line.sidedef[1];
			if ((a->Flags | b->Flags) & (WALLF_POLYOBJ | WALLF_BLOCKRENDERING)) continue;
			const auto transmission = [&line](const side_t *side)
			{
				if (!side->GetTexture(side_t::mid).isValid()) return 1.f;
				const double alpha = side->alpha == DBL_MAX ? line.alpha : side->alpha;
				return float(1. - clamp(alpha, 0., 1.));
			};
			const float clear = min(transmission(a), transmission(b));
			if (clear == 0.f) continue;

			const double width = line.Delta().Length();
			if (width < minWidth) continue;
			const auto midpoint = (line.v1->fPos() + line.v2->fPos()) * .5;
			const auto clearance = [&](const DVector2 &point)
			{
				return min(front->ceilingplane.ZatPoint(point), back->ceilingplane.ZatPoint(point))
					- max(front->floorplane.ZatPoint(point), back->floorplane.ZatPoint(point));
			};
			const double height = min(clearance(line.v1->fPos()), clearance(line.v2->fPos()));
			if (height < minHeight) continue;
			const bool window = daylight && GetUDMFInt(Level, UDMF_Line, lineMap[line.Index()],
				"user_hc_daylightwindow");
			const float opening = clear * float(min(1., width / 80.) * min(1., height / 72.));
			for (int face = 0; face < 2; ++face)
			{
				auto *side = line.sidedef[face];
				auto &room = samples[side->sector->Index()];
				const auto &donor = face == 0 ? second : first;
				if (!room.Eligible || room.Area <= 0) continue;
				const float reach = opening * float(sqrt(min(1., width * 224. / room.Area)
					* min(1., 184. / max(1., (room.Center - midpoint).Length()))));
				const float difference = float(donor.Light - room.Light);

				float sun = 0.f;
				if (daylight && donor.Sky && !room.Sky)
				{
					const double floor = side->sector->floorplane.ZatPoint(midpoint);
					const double outside = line.sidedef[1 - face]->sector->floorplane.ZatPoint(midpoint);
					const double sill = max(0., outside - floor);
					const double ceiling = side->sector->ceilingplane.ZatPoint(midpoint);
					const double lintel = ceiling - min(front->ceilingplane.ZatPoint(midpoint), back->ceilingplane.ZatPoint(midpoint));
					const bool framed = window || sill >= 12. || lintel >= 12. || clear < 1.f || (line.flags & ML_BLOCKING);
					const auto inward = room.Center - midpoint;
					const auto edge = line.Delta();
					const double incidence = abs(edge.X * inward.Y - edge.Y * inward.X)
						/ (width * max(1., inward.Length()));
					sun = (2.f * daylight / (1.f + daylight)) * reach
						* min(96.f, (framed ? 52.f : 34.f) + max(0.f, difference) * .48f)
						* float(max(.50, 1. - sill / 256.) * (.65 + .35 * incidence));
				}
				room.Daylight = max(room.Daylight, sun);
				openings.Push({unsigned(side->sector->Index()),
					unsigned(line.sidedef[1 - face]->sector->Index()), unsigned(side->Index()),
					reach * bleedScale, sun});
			}
		}
	}
	if (bleed && openings.Size())
	{
		struct Donor { float Light; FVector3 Color; };
		TArray<Donor> previous;
		previous.Resize(samples.Size());
		// Propagate from a snapshot per hop, so line order cannot change the gradient.
		for (int hop = 0; hop < 3; ++hop)
		{
			for (unsigned i = 0; i < samples.Size(); ++i)
			{
				const auto &sample = samples[i];
				previous[i] = {min(255.f, sample.Light + sample.Texture + sample.Daylight + sample.Bleed),
					sectorColor(sample)};
			}
			for (const auto &opening : openings)
			{
				auto &room = samples[opening.Room];
				const float local = room.Light + room.Texture + room.Daylight;
				const auto &donor = previous[opening.Donor];
				const float contribution = (donor.Light - local) * opening.Transmission;
				if (contribution > room.Bleed)
				{
					room.Bleed = contribution;
					room.BleedColor = donor.Color;
				}
			}
		}
	}
	for (const auto &opening : openings)
	{
		auto &side = Level->sides[opening.Side];
		const auto &room = samples[opening.Room];
		const auto &donor = samples[opening.Donor];
		const float direct = max(0.f, float(donor.Light - room.Light)) * opening.Transmission;
		const int edge = int((min(room.Bleed, direct) + opening.Daylight) * .25f + .5f);
		if (!edge || (side.HCAuthoredLighting & side_t::HC_BaseLight)) continue;
		for (int part : {side_t::top, side_t::mid, side_t::bottom})
			if (!(side.HCAuthoredLighting & (side_t::HC_TierLight << part)))
				side.HCAutoLightLift[part] = int8_t(min(edge, 127));
	}

	const auto channel = [](float value) { return uint8_t(clamp(value, 0.f, 255.f) + .5f); };
	const auto rgb = [&](const FVector3 &color)
	{
		return PalEntry(255, channel(color.X * 255.f), channel(color.Y * 255.f), channel(color.Z * 255.f));
	};
	const auto average = [](FTextureID id)
	{
		const PalEntry color = GetAverageColor(id.GetIndex());
		return FVector3(color.r, color.g, color.b) / 255.f;
	};

	// Per-wall light (one int8 offset per wall part, render only). Each wall part takes one value, so only effects that
	// depend on the wall's own direction or shape are baked here: a value that changes with the distance to a door,
	// window or lamp steps from line to line and draws hard seams along a continuous wall.
	const auto lampTexture = [&](FTextureID id)
	{
		if (!id.isValid()) return false;
		if (lampWalls.CheckKey(id)) return true;
		const auto *tex = TexMan.GetGameTexture(id);
		if (!tex) return false;
		const FString name = FString(tex->GetName()).MakeUpper();
		return name.IndexOf("LITE") >= 0 || name.IndexOf("LIGHT") >= 0;
	};
	const float capBright = clamp(float(hc_autowall_cap_bright), 0.f, 127.f), capDark = clamp(float(hc_autowall_cap_dark), 0.f, 127.f);
	// shortcut: the wall copies the room's colors at load, so a script that recolors the sector later no longer reaches these walls.
	const auto mixTo = [&](const FVector3 &color, float amount) { return white + (color - white) * clamp(amount, 0.f, 1.f); };
	const auto vmul = [](const FVector3 &a, const FVector3 &b) { return FVector3(a.X * b.X, a.Y * b.Y, a.Z * b.Z); };
	// Multiplies one wall part's own top/bottom gradient colors (starting from what it shows now). Map-colored parts stay.
	const auto shadePart = [&](side_t &side, sector_t &sector, int part, const FVector3 &top, const FVector3 &bottom)
	{
		const unsigned mask = (side_t::HC_UpperColor | side_t::HC_LowerColor | side_t::HC_OwnColors) << part;
		if (!side.textures[part].texture.isValid() || (side.HCAuthoredLighting & mask)) return;
		const auto c0 = side.GetSpecialColor(part, side_t::walltop, &sector), c1 = side.GetSpecialColor(part, side_t::wallbottom, &sector);
		side.SetSpecialColor(part, side_t::walltop, PalEntry(255, channel(c0.r * top.X), channel(c0.g * top.Y), channel(c0.b * top.Z)));
		side.SetSpecialColor(part, side_t::wallbottom, PalEntry(255, channel(c1.r * bottom.X), channel(c1.g * bottom.Y), channel(c1.b * bottom.Z)));
	};
	const auto liftPart = [&](side_t &side, int part, float value)
	{
		if (side.HCAuthoredLighting & ((side_t::HC_TierLight << part) | side_t::HC_BaseLight)) return;
		side.HCAutoLightLift[part] = int8_t(clamp(side.HCAutoLightLift[part] + int(lroundf(clamp(value, -capDark, capBright))), -127, 127));
	};
	const auto HC_BakeWallLight = [&](sector_t &sector, const DVector2 &center, float strength, float corridor,
		float ceilingDark, float floorBright, float overhang)
	{
		const auto &room = samples[sector.Index()];
		const float roomLight = room.Light + room.Texture + room.Bleed + room.Daylight;
		// Main light direction from the room center: sky openings, openings to brighter rooms and lamp fixtures.
		// Walls facing it brighten, walls with their back to it darken (one value per wall: no seams).
		DVector2 dir(0, 0);
		for (auto *line : sector.Lines)
		{
			const int face = line->frontsector == &sector ? 0 : 1;
			const auto *side = line->sidedef[face];
			const auto *otherSide = line->sidedef[1 - face];
			const auto *other = otherSide ? otherSide->sector : nullptr;
			if (!side || other == &sector) continue;
			const DVector2 mid = (line->v1->fPos() + line->v2->fPos()) * .5, to = mid - center;
			if (to.Length() <= 1) continue;
			float weight = 0.f;
			if (lampTexture(side->GetTexture(side_t::mid))) weight = 1.f;
			else if (other && line->Delta().Length() >= minWidth && !line->special && !(line->flags & (ML_BLOCKSIGHT | ML_BLOCKEVERYTHING)))
			{
				const double opening = min(sector.ceilingplane.ZatPoint(mid), other->ceilingplane.ZatPoint(mid))
					- max(sector.floorplane.ZatPoint(mid), other->floorplane.ZatPoint(mid));
				const auto &donor = samples[other->Index()];
				if (opening >= minHeight)
					weight = donor.Sky ? 1.5f : clamp((donor.Light + donor.Texture + donor.Bleed + donor.Daylight - roomLight - 8.f) / 56.f, 0.f, 1.f);
			}
			if (weight > 0.f) dir += to.Unit() * weight;
		}
		const double dirAmount = min(1., dir.Length());
		if (dirAmount > .05) dir = dir.Unit();
		FVector3 liquid(0, 0, 0);	// this room's floor is a liquid: its color glows softly on the lower walls
		if (tintLiquid)
		{
			const auto id = sector.GetTexture(sector_t::floor);
			const auto *flat = TexMan.GetGameTexture(id);
			const FString name = flat ? FString(flat->GetName()).MakeUpper() : FString();
			if (flat && (flat->isGlowing() || name.IndexOf("NUKAGE") >= 0 || name.IndexOf("LAVA") >= 0 || name.IndexOf("BLOOD") >= 0
				|| name.IndexOf("SLIME") >= 0 || name.IndexOf("WATER") >= 0))
				liquid = (hue(id) + white) * .5f;	// half-saturated: reflected light is soft
		}
		for (auto *line : sector.Lines)
		{
			const int face = line->frontsector == &sector ? 0 : 1;
			auto *sidePtr = line->sidedef[face];
			const auto *otherSide = line->sidedef[1 - face];
			auto *other = otherSide ? otherSide->sector : nullptr;
			if (!sidePtr || other == &sector || (sidePtr->Flags & WALLF_POLYOBJ)) continue;
			auto &side = *sidePtr;
			if (side.HCAuthoredLighting & side_t::HC_BaseLight) continue;
			const DVector2 delta = line->Delta();
			const double length = delta.Length();
			if (length < 1) continue;
			const DVector2 normal = DVector2(delta.Y, -delta.X) * ((face == 0 ? 1. : -1.) / length);	// into the room
			const DVector2 mid = (line->v1->fPos() + line->v2->fPos()) * .5;
			const bool solid = !other || min(sector.ceilingplane.ZatPoint(mid), other->ceilingplane.ZatPoint(mid))
				- max(sector.floorplane.ZatPoint(mid), other->floorplane.ZatPoint(mid)) < 32;
			float parts[3] = {0, 0, 0};
			if (wallDir && dirAmount > .05)
				for (auto &part : parts) part += 8.f * strength * float((normal | dir) * dirAmount);
			if (wallTiers)
			{
				parts[side_t::top] -= 12.f * strength * ceilingDark;
				parts[side_t::bottom] += 10.f * strength * floorBright;
			}
			if (corridor > 0 && solid)
				for (auto &part : parts) part -= corridor;
			for (auto &part : parts) part -= overhang * .5f;	// under a low overhang
			// Lower walls: grime at the base of solid walls (warm, dark), a liquid floor's color reflected up.
			FVector3 bottom = white;
			if (tintGrime && solid) bottom = vmul(bottom, mixTo(FVector3(.93f, .9f, .86f), tintFx));
			if ((liquid | liquid) > 0) bottom = vmul(bottom, mixTo(liquid, .3f * tintFx));
			if (bottom != white)
				for (int part : {side_t::top, side_t::mid, side_t::bottom})
					if (!(side.textures[part].flags & side_t::part::UseOwnSpecialColors)) shadePart(side, sector, part, white, bottom);
			// Step and ledge faces (the lower part toward a higher floor) darken toward their base.
			if (stepFx && other && other->floorplane.ZatPoint(mid) > sector.floorplane.ZatPoint(mid) + 1)
				shadePart(side, sector, side_t::bottom, white, mixTo(FVector3(.7f, .7f, .7f), .35f * stepFx));
			for (int part : {side_t::top, side_t::mid, side_t::bottom})
			{
				if (side.HCAuthoredLighting & (side_t::HC_TierLight << part)) continue;
				const int value = side.HCAutoLightLift[part] + int(lroundf(clamp(parts[part], -capDark, capBright)));
				side.HCAutoLightLift[part] = int8_t(clamp(value, -127, 127));
			}
		}
	};

	// Wall brightness per room for the glow and wall gradient. Sectors joined by an open line at the same floor and
	// ceiling height with the same floor texture are one room: they share the value, so a room split into sectors
	// (3D floors, trim, lights) shades its walls alike. Only drawn wall parts count (no zero-height tiers).
	TArray<double> wallSums(Level->sectors.Size(), true), wallLengths(Level->sectors.Size(), true);
	TArray<int> roomOf(Level->sectors.Size(), true);
	for (unsigned i = 0; i < roomOf.Size(); ++i) { roomOf[i] = int(i); wallSums[i] = wallLengths[i] = 0; }
	const auto findRoom = [&](int i) { while (roomOf[i] != i) i = roomOf[i] = roomOf[roomOf[i]]; return i; };
	for (auto &sector : Level->sectors)
	{
		for (const auto *line : sector.Lines)
		{
			const int face = line->frontsector == &sector ? 0 : 1;
			const auto *side = line->sidedef[face];
			if (!side) continue;
			const auto *back = line->sidedef[1 - face] ? line->sidedef[1 - face]->sector : nullptr;
			const auto mid = (line->v1->fPos() + line->v2->fPos()) * .5;
			const double length = line->Delta().Length();
			if (back && back != &sector && fabs(back->floorplane.ZatPoint(mid) - sector.floorplane.ZatPoint(mid)) < 1
				&& fabs(back->ceilingplane.ZatPoint(mid) - sector.ceilingplane.ZatPoint(mid)) < 1
				&& back->GetTexture(sector_t::floor) == sector.GetTexture(sector_t::floor))
				roomOf[findRoom(sector.Index())] = findRoom(back->Index());
			for (int part : {side_t::mid, side_t::top, side_t::bottom})
			{
				const auto tex = side->GetTexture(part);
				if (!tex.isValid()) continue;
				if (back && part == side_t::top && back->ceilingplane.ZatPoint(mid) >= sector.ceilingplane.ZatPoint(mid) - 1) continue;
				if (back && part == side_t::bottom && back->floorplane.ZatPoint(mid) <= sector.floorplane.ZatPoint(mid) + 1) continue;
				const auto c = average(tex);
				wallSums[sector.Index()] += length * max(c.X, max(c.Y, c.Z));
				wallLengths[sector.Index()] += length;
				break;
			}
		}
	}
	TArray<double> roomSums(roomOf.Size(), true), roomLengths(roomOf.Size(), true);
	for (unsigned i = 0; i < roomOf.Size(); ++i) roomSums[i] = roomLengths[i] = 0;
	for (unsigned i = 0; i < roomOf.Size(); ++i)
	{
		const int r = findRoom(int(i));
		roomSums[r] += wallSums[i];
		roomLengths[r] += wallLengths[i];
	}
	const auto roomWallBright = [&](const sector_t &sector)
	{
		const int r = findRoom(sector.Index());
		return roomLengths[r] > 0 ? float(roomSums[r] / roomLengths[r]) : .5f;
	};

	int textureCount = 0, bleedCount = 0, daylightCount = 0;
	for (auto &sector : Level->sectors)
	{
		const auto &sample = samples[sector.Index()];
		if (!sample.Eligible) continue;
		const auto authored = sector.HCAuthoredLighting;
		const auto tint = sectorColor(sample);
		const auto color = sample.ColorAllowed ? rgb(tint) : rgb(white);
		const auto setSpecial = [&](int slot, const FVector3 &value)
		{
			const auto baked = rgb(value);
			if (!baked.isWhite() && !(authored & (1 << slot)) && sector.SpecialColors[slot] == 0xffffffff)
				sector.HCAutoSpecialColors[slot] = baked;
		};
		if (spriteTint && !(authored & (1 << sector_t::sprites)))
			setSpecial(sector_t::sprites, white + (tint - white) * spriteTint);
		if (floorTint && !(authored & (1 << sector_t::floor)))
			setSpecial(sector_t::floor, white + (tint - white) * floorTint);

		float ceilingDark = 0.f, floorBright = 0.f;	// for the per-wall tier split
		if ((glow && glowHeight) || skyGlow || shade || bounce || wallTiers)
		{
			// Fake indirect light: a flat brighter than the room's walls throws its color up/down the walls (glow),
			// a darker one shades them (vertical gradient). The brightness gap sets the glow height.
			const float roomHeight = float(sector.ceilingplane.ZatPoint(sector.centerspot) - sector.floorplane.ZatPoint(sector.centerspot));
			const auto peakOf = [](const FVector3 &c) { return max(c.X, max(c.Y, c.Z)); };
			const float wallBright = roomWallBright(sector);
			// Trim strips (building ledges a few units wide) are not rooms: a glow there lights a whole facade.
			double perimeter = 0;
			for (const auto *line : sector.Lines) perimeter += line->Delta().Length();
			const bool thinStrip = perimeter > 0 && 2. * sample.Area / perimeter < 16.;
			// The room's light level colors the bounce too: dim rooms throw less.
			const float lightScale = clamp(sample.Light / 192.f, .3f, 1.25f);
			for (int plane : {sector_t::floor, sector_t::ceiling})
			{
				const bool ceiling = plane == sector_t::ceiling;
				const auto id = sector.GetTexture(plane);
				const bool outdoor = ceiling && sample.Sky;
				const auto *flat = TexMan.GetGameTexture(id);
				// Outdoor floors throw no glow: each street sector would glow its own amount and band the facades.
				if (!id.isValid() || (outdoor && !skyGlow) || (!ceiling && sample.Sky)) continue;
				const auto surface = average(outdoor ? GetSkyTexture(&sector, plane, 0) : id);
				const float luminance = surface.X * .2126f + surface.Y * .7152f + surface.Z * .0722f;
				// Bright/dark and glow color come from the flat's brightest pixels (its lamps), not its dark average.
				PalEntry hl = outdoor ? PalEntry(255, 255, 255, 255) : PalEntry(GetHighlightColor(id.GetIndex()));
				const FVector3 highlight(hl.r / 255.f, hl.g / 255.f, hl.b / 255.f);
				const float peak = outdoor ? 1.f : max(highlight.X, max(highlight.Y, highlight.Z));
				const unsigned colorBit = sector_t::HC_FloorGlowColor << plane;
				const unsigned heightBit = sector_t::HC_FloorGlowHeight << plane;
				const bool authoredColor = (authored & colorBit) || sector.GetGlowColor(plane) != 0;
				const bool authoredHeight = (authored & heightBit) || sector.GetGlowHeight(plane) != 0;
				const bool textureGlow = flat && flat->isGlowing();
				// Brightness of the flat by its strongest channel, so saturated light panels (green, red) count as bright.
				// Lamp flats (TLITE*, GRNLITE*, ...) are not brighter by pixel value than plain flats, so the name counts too.
				const FString flatName = flat ? FString(flat->GetName()).MakeUpper() : FString();
				const bool lampName = flatName.IndexOf("LITE") >= 0 || flatName.IndexOf("LIGHT") >= 0;
				// Saturated flats (lava, blood, slime, colored panels) read as emissive by their colored highlights.
				const float saturation = peak > .01f ? (peak - min(highlight.X, min(highlight.Y, highlight.Z))) / peak : 0.f;
				const float planeBright = lampName ? 1.f : max(peakOf(surface), saturation > .5f ? peak * .9f : 0.f);
				const float gap = planeBright - wallBright;	// > 0: the flat is brighter than the walls
				const float bright = lampName ? 1.f : clamp(gap / .3f, 0.f, 1.f);
				const float dark = lampName ? 0.f : clamp((-gap - .08f) / .25f, 0.f, 1.f);
				// Lamps glow in their highlight color; other flats bounce their average color.
				const bool emissive = lampName || saturation > .5f;
				const auto vivid = emissive ? highlight * (1.f / max(peak, .01f)) : surface * (1.f / max(planeBright, .01f));
				const auto glowColor = rgb(outdoor ? surface * (1.15f * max(1.f, glow))
					: vivid * min(1.f, glow * (.35f + .65f * bright) * lightScale));
				// A floor or ceiling whose color the map changed does not look like its texture: no automatic glow from it.
				const bool planeColored = sector.SpecialColors[plane] != 0xffffffff;
				if (!textureGlow && !thinStrip && !(planeColored && !authoredColor) && (outdoor || (glow && glowHeight && (gap > .02f || authoredColor))))
				{
					if (!authoredColor && !glowColor.isBlack())
						sector.HCAutoGlowColors[plane] = glowColor;
					if (!authoredHeight)
						sector.HCAutoGlowHeights[plane] = outdoor ? 128.f
							: clamp(roomHeight * clamp(gap * .8f, .08f, .5f), 8.f, glowHeight * 4.f);
				}

				if (outdoor || textureGlow) continue;
				if (ceiling) ceilingDark = dark;
				else floorBright = bright;
				const float floorBounce = !ceiling && bright > 0 ? bounce * bright : 0.f;
				if ((shade && dark > 0) || floorBounce)
				{
					// Dark flat: tint toward a dark version of its own color; bright floor: its hue.
					const float depth = min(1.f, shade * 3.f) * dark * .8f;
					const auto gradient = (white + (hue(id) - white) * floorBounce) * (1.f - depth)
						+ surface * (.5f * depth);
					setSpecial(ceiling ? sector_t::walltop : sector_t::wallbottom, gradient);
				}
			}
		}

		// Low or narrow indoor rooms get less light: up to -lowDark at a third of lowHeight (ceiling height or the
		// width between side walls), none at lowHeight. Only where the level matches a neighbor (an unlit default).
		float squeeze = 0.f, corridor = 0.f;
		const double roomZ = sector.ceilingplane.ZatPoint(sector.centerspot) - sector.floorplane.ZatPoint(sector.centerspot);
		if (lowDark && !sample.Sky && roomZ > 0 && !(authored & sector_t::HC_Brightness))
		{
			bool sameNeighbor = false, open = false;
			double perimeter = 0, walls = 0;
			for (const auto *line : sector.Lines)
			{
				const auto *other = line->frontsector == &sector ? line->backsector : line->frontsector;
				if (other == &sector) continue;
				const double length = line->Delta().Length();
				perimeter += length;
				if (!other) { walls += length; continue; }
				sameNeighbor |= other->lightlevel == sector.lightlevel;
				const auto mid = (line->v1->fPos() + line->v2->fPos()) * .5;
				const double opening = min(sector.ceilingplane.ZatPoint(mid), other->ceilingplane.ZatPoint(mid))
					- max(sector.floorplane.ZatPoint(mid), other->floorplane.ZatPoint(mid));
				if (opening < 32) walls += length;
				else open = true;
			}
			if (sameNeighbor)
			{
				const double ramp = lowHeight * 2. / 3.;
				double narrow = 0;
				// A corridor: walls along it, open at an end, much longer than wide (perimeter^2/area 20 = about 2.6:1).
				if (open && walls > 0 && sample.Area > 0 && perimeter * perimeter / sample.Area >= 20.)
					narrow = clamp((lowHeight - 2. * sample.Area / walls) / ramp, 0., 1.);
				const double low = clamp((lowHeight - roomZ) / ramp, 0., 1.);
				// Corridors: by default only the side walls darken, the floor and ceiling keep the room light.
				if (corridorWalls && narrow > low) corridor = lowDark * float(narrow);
				squeeze = lowDark * float(corridorWalls ? low : max(low, narrow));
			}
		}

		// Under an overhang: a neighbor's ceiling much higher than this room's, or a solid 3D floor above the floor.
		float overhang = 0.f;
		if (overhangDark && !sample.Sky)
		{
			for (const auto *line : sector.Lines)
			{
				const auto *other = line->frontsector == &sector ? line->backsector : line->frontsector;
				if (!other || other == &sector || samples[other->Index()].Sky) continue;
				const auto mid = (line->v1->fPos() + line->v2->fPos()) * .5;
				const double diff = other->ceilingplane.ZatPoint(mid) - sector.ceilingplane.ZatPoint(mid);
				const double opening = min(sector.ceilingplane.ZatPoint(mid), other->ceilingplane.ZatPoint(mid))
					- max(sector.floorplane.ZatPoint(mid), other->floorplane.ZatPoint(mid));
				if (diff >= 32 && opening >= 32) overhang = max(overhang, float(clamp(diff / 128., 0., 1.)));
			}
			for (const auto *rover : sector.e->XFloor.ffloors)
				if ((rover->flags & FF_EXISTS) && (rover->flags & FF_SOLID) && rover->bottom.plane
					&& rover->bottom.plane->ZatPoint(sector.centerspot) > sector.floorplane.ZatPoint(sector.centerspot) + 64)
					overhang = 1.f;
			overhang *= overhangDark;
		}
		int floorLift = 0;
		if (!(authored & sector_t::HC_Brightness) && !sample.Sky)
		{
			const float small = smallFloor * float(clamp(1. - sqrt(max(0., sample.Area)) / 256., 0., 1.));	// rooms under 256x256
			floorLift = int(lroundf(-small - overhang));
		}
		// Outdoors: walls facing the sun (the shadow direction) brighten, walls turned away darken. Color follows the
		// sky: by day the key light is warm and the shade takes the sky's cool fill color; at night (a dark sky) the key
		// is cool moonlight, weaker, and the shade keeps the night sky's hue. Values depend only on the wall's facing.
		if (sample.Sky && (sunLift || skyTint || sunColor))
		{
			const DVector2 sun2(sunDir.X, sunDir.Y);
			const double sunLen = sun2.Length();
			const auto sky = average(GetSkyTexture(&sector, sector_t::ceiling, 0));
			const float skyPeak = max(.01f, max(sky.X, max(sky.Y, sky.Z)));
			const float night = clamp((.4f - (sky.X * .2126f + sky.Y * .7152f + sky.Z * .0722f)) / .3f, 0.f, 1.f);
			FVector3 fill = sky * (1.f / skyPeak);
			FVector3 key = FVector3(1.f, .93f, .84f) * (1.f - night) + FVector3(.86f, .92f, 1.f) * night;
			float lift = sunLift * (1.f - .5f * night);
			// MAPINFO hc_timeofday: key light and its complementary sky fill (lit faces warm, shade cool, or the reverse at night).
			static const struct { FVector3 Key, Fill; float Lift; } times[4] = {
				{ {.84f, .9f, 1.f}, {.8f, .86f, 1.f}, .5f },	// night: cool moonlight, blue shade
				{ {1.f, .82f, .92f}, {.82f, .78f, 1.f}, .65f },	// dusk: pink-magenta key, violet shade
				{ {1.f, .95f, .86f}, {.88f, .94f, 1.f}, 1.f },	// day: warm white sun, sky-blue shade
				{ {1.f, .8f, .6f}, {.84f, .88f, 1.f}, .9f },	// afternoon: orange sun, cool blue shade
			};
			const int timeOfDay = Level->info ? Level->info->hcTimeOfDay : -1;
			if (timeOfDay >= 0 && timeOfDay < 4)
			{
				key = times[timeOfDay].Key; fill = times[timeOfDay].Fill; lift = sunLift * times[timeOfDay].Lift;
				// The whole outdoor scene shares the light: floors and things outside take a little of the key color.
				const auto keyTint = mixTo(key, sunColor * .5f);
				for (int slot : {sector_t::floor, sector_t::sprites})
				{
					const auto old = sector.HCAutoSpecialColors[slot].a ? FVector3(sector.HCAutoSpecialColors[slot].r, sector.HCAutoSpecialColors[slot].g,
						sector.HCAutoSpecialColors[slot].b) / 255.f : white;
					setSpecial(slot, vmul(old, keyTint));
				}
			}
			for (auto *line : sector.Lines)
			{
				const int face = line->frontsector == &sector ? 0 : 1;
				auto *side = line->sidedef[face];
				if (!side || (side->Flags & WALLF_POLYOBJ)) continue;
				const DVector2 delta = line->Delta();
				const double length = delta.Length();
				if (length < 1) continue;
				const DVector2 normal = DVector2(delta.Y, -delta.X) * ((face == 0 ? 1. : -1.) / length);
				const float facing = sunLen > .01 ? float(normal | (sun2 / sunLen)) * float(min(1., sunLen * 1.5)) : 0.f;
				// With a MAPINFO time of day every outdoor wall carries some of its mood (ambient), facing sets the lit/shade split.
				const float ambient = timeOfDay >= 0 && timeOfDay < 4 ? .4f : 0.f;
				const float lit = ambient + (1.f - ambient) * max(0.f, facing), shaded = ambient + (1.f - ambient) * max(0.f, -facing);
				const float fillAmount = ambient ? sunColor * shaded : skyTint * (.5f + .5f * max(0.f, -facing));
				const auto color = vmul(mixTo(key, sunColor * lit), mixTo(fill, fillAmount));
				for (int part : {side_t::top, side_t::mid, side_t::bottom})
				{
					if (lift) liftPart(*side, part, lift * facing);
					if (color != white) shadePart(*side, sector, part, color, color);
				}
			}
		}
		if (!sample.Sky && (tintLiquid || tintGrime || wallDir || wallTiers || corridor > 0 || overhang > 0 || stepFx))
			HC_BakeWallLight(sector, samples[sector.Index()].Center, wallFx, corridor, ceilingDark, floorBright, overhang);

		// Keep explicit brightness, including zero, while using it as a donor for missing properties.
		const int total = authored & sector_t::HC_Brightness ? 0
			: clamp(int(lroundf(sample.Texture + sample.Bleed + sample.Daylight - squeeze)), -255, 255);
		const auto cool = sample.ColorAllowed ? uint8_t(min(24, int(sample.Daylight * .35f + .5f))) : uint8_t(0);
		PalEntry fadeColor(0u);
		uint8_t density = 0;
		if (fade && HC_CanFadeSector(sector))
		{
			fadeColor = rgb(FVector3(.22f, .27f, .34f) * fade + tint * (.05f * fade));
			if (!(authored & sector_t::HC_FogDensity) && !sector.Colormap.FogDensity)
				density = channel((sample.Light < 144 ? 40.f : 24.f) * fade);
			// A zero inferred density would fall back to the engine's stronger default fog.
			if (!density && !sector.Colormap.FogDensity && !(authored & sector_t::HC_FogDensity))
				fadeColor = 0u;
		}
		textureCount += sample.Texture >= .5f;
		bleedCount += sample.Bleed >= .5f;
		daylightCount += sample.Daylight >= .5f;
		if (!total && !floorLift && !cool && color.isWhite() && fadeColor == 0) continue;
		sectors.Push(HCAutoSectorLight{unsigned(sector.Index()), int16_t(total), cool, color, fadeColor, density, int8_t(clamp(floorLift, -127, 127))});
	}
	Printf(GStrings.GetString("HC_AUTO_LIGHT_COUNTS"), Level->MapName.GetChars(),
		textureCount, bleedCount, daylightCount, (I_nsTime() - bakeStart) / 1e6);
}

// Scoped to rendering, like sector darkening. Savegames and play simulation retain authored values.
class HC_RenderSectorLighting
{
	FLevelLocals &Level;
	struct SectorState { short Light; FColormap Colormap; int FloorLight; };
	TArray<SectorState> SavedSectors;

public:
	explicit HC_RenderSectorLighting(FLevelLocals &level) : Level(level)
	{
		SavedSectors.Resize(Level.AutoSectorLights.Size());
		for (unsigned i = 0; i < SavedSectors.Size(); ++i)
		{
			const auto &entry = Level.AutoSectorLights[i];
			auto &sector = Level.sectors[entry.Sector];
			auto &color = sector.Colormap.LightColor;
			SavedSectors[i] = {sector.lightlevel, sector.Colormap, sector.planes[sector_t::floor].Light};
			sector.planes[sector_t::floor].Light += entry.FloorLift;
			sector.lightlevel = clamp(sector.lightlevel + entry.Lift, 0, 255);
			if ((entry.Cool || !entry.Color.isWhite()) && HC_CanTintSector(sector))
			{
				const PalEntry daylight(255 - entry.Cool, 255 - entry.Cool / 2, 255);
				color.SetRGB(entry.Color.Modulate(daylight));
			}
			if (entry.Fade.a && HC_CanFadeSector(sector))
			{
				sector.Colormap.FadeColor.SetRGB(entry.Fade);
				if (!sector.Colormap.FogDensity) sector.Colormap.FogDensity = entry.FogDensity;
			}
		}
	}

	~HC_RenderSectorLighting()
	{
		for (unsigned i = 0; i < SavedSectors.Size(); ++i)
		{
			auto &sector = Level.sectors[Level.AutoSectorLights[i].Sector];
			sector.lightlevel = SavedSectors[i].Light;
			sector.Colormap = SavedSectors[i].Colormap;
			sector.planes[sector_t::floor].Light = SavedSectors[i].FloorLight;
		}
	}
};

sector_t* RenderView(player_t* player)
{
	HC_SectorDarken hcDarken;
	HC_RenderSectorLighting hcLighting(level);
	R_SetupSplitGraphics();
	hw_SetupSplitLighting();

	auto RenderState = screen->RenderState();
	RenderState->SetVertexBuffer(screen->mVertexData);
	screen->mVertexData->Reset();
	hw_postprocess.SetTonemapMode(level.info ? level.info->tonemap : ETonemapMode::None);

	if (level.flags3 & LEVEL3_NOAMBIENTOCCLUSION)
	{
		hw_postprocess.SetNoAmbientOcclusion();
	}

	sector_t* retsec;
	if (!V_IsHardwareRenderer())
	{
		screen->SetActiveRenderTarget();	// only relevant for Vulkan

		if (!swdrawer) swdrawer = new SWSceneDrawer;
		retsec = swdrawer->RenderView(player);
	}
	else
	{
		hw_ClearFakeFlat();

		iter_dlightf = iter_dlight = draw_dlight = draw_dlightf = 0;

		checkBenchActive();

		// reset statistics counters
		ResetProfilingData();

		// Get this before everything else
		if (cl_capfps || r_NoInterpolate) r_viewpoint.TicFrac = 1.;
		else r_viewpoint.TicFrac = I_GetTimeFrac();

		screen->mLights->Clear();
		screen->mBones->Clear();
		screen->mViewpoints->Clear();

		// NoInterpolateView should have no bearing on camera textures, but needs to be preserved for the main view below.
		bool saved_niv = NoInterpolateView;
		NoInterpolateView = false;

		// Shader start time does not need to be handled per level. Just use the one from the camera to render from.
		if (player->camera)
			CheckTimer(*RenderState, player->camera->Level->ShaderStartTime);

		// Draw all canvases that changed
		for (FCanvas* canvas : AllCanvases)
		{
			if (canvas->Tex && canvas->Tex->CheckNeedsUpdate())
			{
				screen->RenderTextureView(canvas->Tex, [=](IntRect& bounds)
					{
						screen->SetViewportRects(&bounds);
						Draw2D(&canvas->Drawer, *screen->RenderState(), 0, 0, canvas->Tex->GetWidth(), canvas->Tex->GetHeight());
						canvas->Drawer.Clear();
					});
				canvas->Tex->SetUpdated(true);
			}
		}

		// prepare all camera textures that have been used in the last frame.
		// This must be done for all levels, not just the primary one!
		for (auto Level : AllLevels())
		{
			Level->canvasTextureInfo.UpdateAll([&](AActor* camera, FCanvasTexture* camtex, double fov)
				{
					screen->RenderTextureView(camtex, [=](IntRect& bounds)
						{
							FRenderViewpoint texvp;
							float ratio = camtex->aspectRatio / Level->info->pixelstretch;
							RenderViewpoint(texvp, camera, &bounds, fov, ratio, ratio, false, false);
						});
				});
		}
		NoInterpolateView = saved_niv;

		// now render the main view
		float fovratio;
		float ratio = r_viewwindow.WidescreenRatio;
		if (r_viewwindow.WidescreenRatio >= 1.3f)
		{
			fovratio = 1.333333f;
		}
		else
		{
			fovratio = ratio;
		}

		screen->ImageTransitionScene(true); // Only relevant for Vulkan.

		int locals[MAXPLAYERS];
		const int localcount = (player == &players[consoleplayer] && vr_mode == 0 && !automapactive) ? G_GetLocalPlayers(locals) : 1;
		if (localcount > 1)
		{
			retsec = RenderSplitViews(locals, localcount);
		}
		else
		{
			gSplitFrame.count = 0;
			hw_SplitscreenActive = false;
			hw_SplitScale = 1.f;
			retsec = RenderViewpoint(r_viewpoint, player->camera, NULL, r_viewpoint.FieldOfView.Degrees(), ratio, fovratio, true, true);
		}
	}
	All.Unclock();
	return retsec;
}
