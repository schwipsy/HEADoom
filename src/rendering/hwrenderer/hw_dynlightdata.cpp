/*
** hw_dynlightdata.cpp
**
** dynamic light application
**
**---------------------------------------------------------------------------
**
** Copyright 2002-2018 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#include "actorinlines.h"
#include "a_dynlight.h"
#include "hw_dynlightdata.h"
#include"hw_cvars.h"
#include "v_video.h"
#include "r_utility.h"
#include "hwrenderer/scene/hw_drawstructs.h"

// If we want to share the array to avoid constant allocations it needs to be thread local unless it'd be littered with expensive synchronization.
thread_local FDynLightData lightdata;

//==========================================================================
//
// Light related CVARs
//
//==========================================================================

// These shouldn't be called 'gl...' anymore...
CVAR (Bool, gl_light_sprites, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG);
CVAR (Bool, gl_light_particles, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG);

// Distance culling for dynamic lights. 0 disables it.
// r_light_distance_cull: a light whose whole radius lies beyond this distance from the camera is skipped.
//   It fades out over the last part of the distance instead of popping.
// r_light_shadow_distance_cull: beyond this distance a light still renders, but casts no shadowmap shadows.
CVAR(Float, r_light_distance_cull, 1800.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Float, r_light_shadow_distance_cull, 1100.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

DVector3 hw_LightCullViewPos;

static constexpr float LIGHT_CULL_FADE = 0.15f; // fraction of the cull distance used for fading out

// Splitscreen: shorter light and shadow distances (fraction of the normal ones).
extern bool hw_SplitscreenActive;
extern float hw_SplitScale;
CVAR(Float, splitscreen_shadowdist, 0.5f, CVAR_ARCHIVE)
CVAR(Float, splitscreen_lightdist, 0.75f, CVAR_ARCHIVE)

// group: measure from the light as seen in that portal group, so lights across linked portals are not culled by their far-away map position.
// HEADoom hybrid lights (mod cvars hc_fakelights_hybrid / _hybridfade): with dynamic lights on, lights within
// hc_fakelights_hybrid of the camera are dynamic, and over the next hc_fakelights_hybridfade units they crossfade
// into the fake-light glows. Returns the dynamic share (1 near, 0 far), or -1 when hybrid is off.
EXTERN_CVAR(Bool, r_dynlights)
EXTERN_CVAR(Int, hc_dynlightmode)
static float hybridStart, hybridFade;
static float lightCullDistance, shadowCullDistance, splitLightDistance, splitShadowDistance;

void hw_SetupSplitLighting()
{
	static auto *on = FindCVar("hc_fakelights", nullptr);
	static auto *hy = FindCVar("hc_fakelights_hybrid", nullptr);
	static auto *bd = FindCVar("hc_fakelights_hybridfade", nullptr);
	lightCullDistance = r_light_distance_cull;
	shadowCullDistance = r_light_shadow_distance_cull;
	splitLightDistance = splitscreen_lightdist;
	splitShadowDistance = splitscreen_shadowdist;

	hybridStart = 0.f;
	if (!r_dynlights || !on || !hy || !bd || !on->GetGenericRep(CVAR_Bool).Bool) return;

	hybridStart = hy->GetGenericRep(CVAR_Float).Float;
	hybridFade = max(1.f, bd->GetGenericRep(CVAR_Float).Float);
	const int mode = hc_dynlightmode;
	// Fake-light actors are managed by the simulation. Keep active dynamic lights at Low or higher.
	const int effectiveMode = mode > 0 ? max(1, mode - hcSplitGraphics.ExtraPlayers) : mode;
	if (effectiveMode < mode)
	{
		hybridStart = 1.f;
		hybridFade = effectiveMode == 2 ? 900.f : 500.f;
	}
}

static float hw_HybridDynShare(float dist)
{
	if (hybridStart <= 0.f) return -1.f;
	return clamp((hybridStart + hybridFade - dist) / hybridFade, 0.f, 1.f);
}

static float hw_DistFade(const DVector3& pos, float radius, const DVector3& viewpos, float fadefrac = LIGHT_CULL_FADE)
{
	const float maxdist = lightCullDistance * (hw_SplitscreenActive && hcSplitGraphics.ExtraPlayers > 0 ? splitLightDistance * hw_SplitScale : 1.f);
	if (maxdist <= 0.f)
		return 1.f;

	// Distance from the camera to the nearest edge of the light's sphere.
	const float edge = float((pos - viewpos).Length()) - radius;
	if (edge >= maxdist)
		return 0.f;

	const float fadestart = maxdist * (1.f - fadefrac);
	if (edge <= fadestart)
		return 1.f;
	return (maxdist - edge) / (maxdist - fadestart);
}

float hw_GlowDistanceFade(const DVector3& pos, float radius, const DVector3& viewpos)
{
	const float share = hw_HybridDynShare(float((pos - viewpos).Length()));
	// fake glows fade in over the last 40% of the light cull distance, eased, so they grow in as you walk up
	// instead of popping (owner request 2026-12-01; dynamic lights keep the short 15% fade)
	float f = hw_DistFade(pos, radius, viewpos, 0.4f);
	f = f * f * (3.f - 2.f * f);
	return f * (share >= 0.f ? 1.f - share : 1.f);
}

float hw_LightDistanceFade(FDynamicLight* light, const DVector3& viewpos, int group)
{
	const DVector3 pos = group >= 0 ? light->PosRelative(group) : light->Pos;
	const float share = hw_HybridDynShare(float((pos - viewpos).Length()));
	return hw_DistFade(pos, light->GetRadius(), viewpos) * (share >= 0.f ? share : 1.f);
}

// r_light_shrink_start: lights farther than this from the camera reach less far, down to r_light_shrink_min of their
// radius at twice the distance. They then touch fewer surfaces you can see, which is what lights cost. 0 = off.
CVAR(Float, r_light_shrink_start, 500.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Float, r_light_shrink_min, 0.5f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
// r_light_maxpersurface: each wall or floor piece uses only its N strongest lights of each kind (normal, subtractive,
// additive). Strength = how far into the light's radius the surface sits. 0 = no limit.
CVAR(Int, r_light_maxpersurface, 0, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

float hw_LightRadiusScale(FDynamicLight* light, const DVector3& viewpos, int group)
{
	const float start = r_light_shrink_start;
	if (start <= 0.f) return 1.f;
	const float d = float(((group >= 0 ? light->PosRelative(group) : light->Pos) - viewpos).Length());
	if (d <= start) return 1.f;
	const float mn = clamp<float>(r_light_shrink_min, 0.1f, 1.f);
	return max(mn, 1.f - (1.f - mn) * (d - start) / start);
}

bool hw_LightShadowCulled(FDynamicLight* light, const DVector3& viewpos, int group)
{
	const double maxdist = shadowCullDistance * (hw_SplitscreenActive && hcSplitGraphics.ExtraPlayers > 0 ? double(splitShadowDistance) * hw_SplitScale : 1.);
	if (hybridStart > 0.f && ((group >= 0 ? light->PosRelative(group) : light->Pos) - viewpos).LengthSquared() > double(hybridStart + hybridFade) * (hybridStart + hybridFade)) return true;	// HEADoom: past the dynamic-light fade (a fake glow there)
	return maxdist > 0. && ((group >= 0 ? light->PosRelative(group) : light->Pos) - viewpos).LengthSquared() > maxdist * maxdist;
}


//==========================================================================
//
// Sets up the parameters to render one dynamic light onto one plane
//
//==========================================================================
bool GetLight(FDynLightData& dld, int group, Plane & p, FDynamicLight * light, bool checkside)
{
	DVector3 pos = light->PosRelative(group);
	float radius = light->GetRadius() * hw_LightRadiusScale(light, hw_LightCullViewPos, group);

	auto dist = fabs(p.DistToPoint((float)pos.X, (float)pos.Z, (float)pos.Y));

	if (radius <= 0.f) return false;
	if (dist > radius) return false;
	if (checkside && p.PointOnSide((float)pos.X, (float)pos.Z, (float)pos.Y))
	{
		return false;
	}

	AddLightToList(dld, group, light, false, 1.f - dist / radius);
	return true;
}

//==========================================================================
//
// Add one dynamic light to the light data list
//
//==========================================================================
void AddLightToList(FDynLightData &dld, int group, FDynamicLight * light, bool forceAttenuate, float weight)
{
	int i = 0;

	// A light whose properties were never applied (or whose spot angles are missing) crashed here with a null read: skip it.
	if (!light->pArgs || !light->pLightFlags) return;

	const float fade = hw_LightDistanceFade(light, hw_LightCullViewPos, group);
	if (fade <= 0.f)
		return;
	if (hw_LightOccluded(light, hw_LightCullViewPos))
		return;

	DVector3 pos = light->PosRelative(group);
	float radius = light->GetRadius() * hw_LightRadiusScale(light, hw_LightCullViewPos, group);

	float cs;
	if (light->IsAdditive())
	{
		cs = 0.2f;
		i = 2;
	}
	else
	{
		cs = 1.0f;
	}
	cs *= fade;

	if (light->target && (light->target->renderflags2 & RF2_LIGHTMULTALPHA))
		cs *= (float)light->target->Alpha;

	// Multiply intensity from GLDEFS
	cs *= (float)light->GetLightDefIntensity();

	float r = light->GetRed() / 255.0f * cs;
	float g = light->GetGreen() / 255.0f * cs;
	float b = light->GetBlue() / 255.0f * cs;

	if (light->IsSubtractive())
	{
		DVector3 v(r, g, b);
		float length = (float)v.Length();

		r = length - r;
		g = length - g;
		b = length - b;
		i = 1;
	}

	float shadowIndex;
	if (screen->mShadowMap.Enabled()) // note: with shadowmaps switched off, we cannot rely on properly set indices anymore.
	{
		shadowIndex = light->mShadowmapIndex + 1.0f;
	}
	else shadowIndex = 1025.f;
	// Store attenuate flag in the sign bit of the float.
	if (light->IsAttenuated() || forceAttenuate) shadowIndex = -shadowIndex;

	float lightType = 0.0f;
	float spotInnerAngle = 0.0f;
	float spotOuterAngle = 0.0f;
	float spotDirX = 0.0f;
	float spotDirY = 0.0f;
	float spotDirZ = 0.0f;
	if (light->IsSpot() && light->pSpotInnerAngle && light->pSpotOuterAngle)
	{
		lightType = 1.0f;
		spotInnerAngle = (float)light->pSpotInnerAngle->Cos();
		spotOuterAngle = (float)light->pSpotOuterAngle->Cos();

		DAngle negPitch = -light->Pitch;
		DAngle Angle = light->Yaw;
		double xzLen = negPitch.Cos();
		spotDirX = float(-Angle.Cos() * xzLen);
		spotDirY = float(-negPitch.Sin());
		spotDirZ = float(-Angle.Sin() * xzLen);
	}

	float *data;
	const int cap = r_light_maxpersurface;
	if (cap > 0 && weight >= 0.f && (int)dld.weights[i].Size() >= cap)
	{
		// full: replace the weakest light of this kind, or drop this one if it is the weakest
		unsigned weakest = 0;
		for (unsigned k = 1; k < dld.weights[i].Size(); k++) if (dld.weights[i][k] < dld.weights[i][weakest]) weakest = k;
		if (weight <= dld.weights[i][weakest]) return;
		dld.weights[i][weakest] = weight;
		data = &dld.arrays[i][weakest * 16];
	}
	else
	{
		dld.weights[i].Push(weight >= 0.f ? weight : 2.f);	// lights added without a weight are never replaced
		data = &dld.arrays[i][dld.arrays[i].Reserve(16)];
	}
	data[0] = float(pos.X);
	data[1] = float(pos.Z);
	data[2] = float(pos.Y);
	data[3] = radius;
	data[4] = r;
	data[5] = g;
	data[6] = b;
	data[7] = shadowIndex;
	data[8] = spotDirX;
	data[9] = spotDirY;
	data[10] = spotDirZ;
	data[11] = lightType;
	data[12] = spotInnerAngle;
	data[13] = spotOuterAngle;
	data[14] = 0.0f; // unused
	data[15] = 0.0f; // unused
}
