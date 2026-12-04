/*
** hw_spritelight.cpp
**
** Light level / fog management / dynamic lights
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

#include <algorithm>
#include "c_dispatch.h"
#include "a_dynlight.h"
#include "p_local.h"
#include "p_effect.h"
#include "g_level.h"
#include "g_levellocals.h"
#include "actorinlines.h"
#include "hw_dynlightdata.h"
#include "hw_shadowmap.h"
#include "hwrenderer/scene/hw_drawinfo.h"
#include "hwrenderer/scene/hw_drawstructs.h"
#include "models.h"
#include <cmath>	// needed for std::floor on mac

template<class T>
T smoothstep(const T edge0, const T edge1, const T x)
{
	auto t = clamp((x - edge0) / (edge1 - edge0), 0.0, 1.0);
	return t * t * (3.0 - 2.0 * t);
}

LightProbe* FindLightProbe(FLevelLocals* level, float x, float y, float z)
{
	LightProbe* foundprobe = nullptr;
	if (level->LightProbes.Size() > 0)
	{
#if 1
		double rcpCellSize = 1.0 / level->LPCellSize;
		int gridCenterX = (int)std::floor(x * rcpCellSize) - level->LPMinX;
		int gridCenterY = (int)std::floor(y * rcpCellSize) - level->LPMinY;
		int gridWidth = level->LPWidth;
		int gridHeight = level->LPHeight;
		float lastdist = 0.0f;
		for (int gridY = gridCenterY - 1; gridY <= gridCenterY + 1; gridY++)
		{
			for (int gridX = gridCenterX - 1; gridX <= gridCenterX + 1; gridX++)
			{
				if (gridX >= 0 && gridY >= 0 && gridX < gridWidth && gridY < gridHeight)
				{
					const LightProbeCell& cell = level->LPCells[gridX + (size_t)gridY * gridWidth];
					for (int i = 0; i < cell.NumProbes; i++)
					{
						LightProbe* probe = cell.FirstProbe + i;
						float dx = probe->X - x;
						float dy = probe->Y - y;
						float dz = probe->Z - z;
						float dist = dx * dx + dy * dy + dz * dz;
						if (!foundprobe || dist < lastdist)
						{
							foundprobe = probe;
							lastdist = dist;
						}
					}
				}
			}
		}
#else
		float lastdist = 0.0f;
		for (unsigned int i = 0; i < level->LightProbes.Size(); i++)
		{
			LightProbe *probe = &level->LightProbes[i];
			float dx = probe->X - x;
			float dy = probe->Y - y;
			float dz = probe->Z - z;
			float dist = dx * dx + dy * dy + dz * dz;
			if (i == 0 || dist < lastdist)
			{
				foundprobe = probe;
				lastdist = dist;
			}
		}
#endif
	}
	return foundprobe;
}

//==========================================================================
//
// Sets a single light value from all dynamic lights affecting the specified location
//
//==========================================================================

// r_light_maxpersprite: an actor is lit by only its N strongest lights (the shadow-map test is the expensive part). 0 = no limit.
CVAR(Int, r_light_maxpersprite, 3, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Bool, hc_fxlightcache, true, 0)	// effects that did not move keep their sprite light 3-6 frames (GetDynSpriteLight below)

// HEADoom: the shadow-map ray test per sprite and light is the costly part of sprite lighting, and moving effects
// (sparks, casings, blood) miss hc_fxlightcache. Reuse a test result for the same light and 32-unit cell for a few
// frames while the light stays put. Thread-local, fixed size, no allocation.
CVAR(Bool, hc_shadowtestcache, true, 0)
static bool HC_ShadowTestCached(FDynamicLight *light, float x, float y, float z)
{
	if (!hc_shadowtestcache) return screen->mShadowMap.ShadowTest(light->Pos, { x, y, z });
	struct Entry { const FDynamicLight *l; int cx, cy, cz; DVector3 lpos; uint64_t frame; bool lit; };
	static thread_local Entry cache[8192];
	static thread_local uint64_t frame, lastft;
	if (screen->FrameTime != lastft) { lastft = screen->FrameTime; frame++; }
	const int cx = int(floorf(x / 32.f)), cy = int(floorf(y / 32.f)), cz = int(floorf(z / 32.f));
	const uintptr_t h = (uintptr_t(light) >> 4) * 2654435761u ^ uintptr_t(cx * 73856093) ^ uintptr_t(cy * 19349663) ^ uintptr_t(cz * 83492791);
	Entry &e = cache[(h ^ (h >> 13)) & 8191];
	if (e.l == light && e.cx == cx && e.cy == cy && e.cz == cz && e.lpos == light->Pos && frame - e.frame < 4 + (h & 3)) return e.lit;
	const bool lit = screen->mShadowMap.ShadowTest(light->Pos, { x, y, z });
	e = { light, cx, cy, cz, light->Pos, frame, lit };
	return lit;
}

void HWDrawInfo::GetDynSpriteLight(AActor *self, float x, float y, float z, FSection *sec, int portalgroup, float *out)
{
	struct Cand { FDynamicLight *light; float frac; };
	static thread_local TArray<Cand> cands;
	cands.Clear();
	FDynamicLight *light;
	float frac, lr, lg, lb;
	float radius;

	out[0] = out[1] = out[2] = 0.f;

	LightProbe* probe = FindLightProbe(Level, x, y, z);
	if (probe)
	{
		out[0] = probe->Red;
		out[1] = probe->Green;
		out[2] = probe->Blue;
	}

	// Go through both light lists
	if (Level->lightlists.flat_dlist.SSize() > sec->Index())
	{
		TMap<FDynamicLight *, std::unique_ptr<FLightNode>>::Iterator it(Level->lightlists.flat_dlist[sec->Index()]);
		TMap<FDynamicLight *, std::unique_ptr<FLightNode>>::Pair *pair;
		while (it.NextPair(pair))
		{
			auto node = pair->Value.get();
			if (!node) continue;

			light=node->lightsource;
			if (!light->pArgs || !light->pLightFlags) continue;
			if (light->ShouldLightActor(self))
			{
				const float distfade = hw_LightDistanceFade(light, Viewpoint.Pos, portalgroup);
				if (distfade <= 0.f || hw_LightOccluded(light, Viewpoint.Pos)) continue;

				float dist;
				FVector3 L;

				// This is a performance critical section of code where we cannot afford to let the compiler decide whether to inline the function or not.
				// This will do the calculations explicitly rather than calling one of AActor's utility functions.
				if (Level->Displacements.size > 0)
				{
					int fromgroup = light->Sector->PortalGroup;
					int togroup = portalgroup;
					if (fromgroup == togroup || fromgroup == 0 || togroup == 0) goto direct;

					DVector2 offset = Level->Displacements.getOffset(fromgroup, togroup);
					L = FVector3(x - (float)(light->X() + offset.X), y - (float)(light->Y() + offset.Y), z - (float)light->Z());
				}
				else
				{
				direct:
					L = FVector3(x - (float)light->X(), y - (float)light->Y(), z - (float)light->Z());
				}

				dist = (float)L.LengthSquared();
				radius = light->GetRadius() * hw_LightRadiusScale(light, Viewpoint.Pos, portalgroup);

				if (dist < radius * radius)
				{
					dist = sqrtf(dist);	// only calculate the square root if we really need it.

					frac = (1.0f - (dist / radius)) * distfade;

					if (light->IsSpot() && light->pSpotInnerAngle && light->pSpotOuterAngle)
					{
						L *= -1.0f / dist;
						DAngle negPitch = -light->Pitch;
						DAngle Angle = light->Yaw;
						double xyLen = negPitch.Cos();
						double spotDirX = -Angle.Cos() * xyLen;
						double spotDirY = -Angle.Sin() * xyLen;
						double spotDirZ = -negPitch.Sin();
						double cosDir = L.X * spotDirX + L.Y * spotDirY + L.Z * spotDirZ;
						frac *= (float)smoothstep(light->pSpotOuterAngle->Cos(), light->pSpotInnerAngle->Cos(), cosDir);
					}

					if (frac > 0) cands.Push({ light, frac });
				}
			}
		}
	}
	const int cap = r_light_maxpersprite;
	if (cap > 0 && (int)cands.Size() > cap)
	{
		std::partial_sort(cands.begin(), cands.begin() + cap, cands.end(), [](const Cand &a, const Cand &b) { return a.frac > b.frac; });
		cands.Resize(cap);
	}
	for (auto &c : cands)
	{
		light = c.light;
		frac = c.frac;
		const bool shadowed = light->shadowmapped && !hw_LightShadowCulled(light, Viewpoint.Pos, portalgroup);
		if (frac > 0 && (!shadowed || (light->GetRadius() > 0 && HC_ShadowTestCached(light, x, y, z))))
		{
			lr = light->GetRed() / 255.0f;
			lg = light->GetGreen() / 255.0f;
			lb = light->GetBlue() / 255.0f;

			if (light->target && (light->target->renderflags2 & RF2_LIGHTMULTALPHA))
			{
				float alpha = (float)light->target->Alpha;
				lr *= alpha;
				lg *= alpha;
				lb *= alpha;
			}

			// Get GLDEFS intensity
			lr *= light->GetLightDefIntensity();
			lg *= light->GetLightDefIntensity();
			lb *= light->GetLightDefIntensity();

			if (light->IsSubtractive())
			{
				float bright = (float)FVector3(lr, lg, lb).Length();
				FVector3 lightColor(lr, lg, lb);
				lr = (bright - lr) * -1;
				lg = (bright - lg) * -1;
				lb = (bright - lb) * -1;
			}

			out[0] += lr * frac;
			out[1] += lg * frac;
			out[2] += lb * frac;
		}
	}
}

// HEADoom: effects (particles, visual thinkers) and clientside actors (blood, debris, casings) pile up to 1000+ after
// fights, and each light here can cost a CPU shadow-map ray (ShadowTest). One that has not moved keeps its light for
// 3-6 frames (staggered by address); a moved one is lit again at once. Clientside thinkers are not saved, which is why a
// reload was fast (owner's performancespot, OPTIMIZATION.md). hc_fxlightcache 0 = every frame.
// shortcut: a light switching on/off or flickering reaches resting effects up to 6 frames late
static bool HC_FxLightCached(const void *key, const FVector3 &pos, float *out, bool store)
{
	struct Entry { const void *p; FVector3 pos; uint64_t frame; float out[3]; };
	static thread_local Entry cache[4096];
	static thread_local uint64_t frame, lastft;
	if (screen->FrameTime != lastft) { lastft = screen->FrameTime; frame++; }
	const uintptr_t h = uintptr_t(key) >> 4;
	Entry &e = cache[(h ^ (h >> 12)) & 4095];
	if (store) { e = { key, pos, frame, { out[0], out[1], out[2] } }; return true; }
	if (!hc_fxlightcache || e.p != key || !(e.pos == pos) || frame - e.frame >= 3 + (h & 3)) return false;
	out[0] = e.out[0]; out[1] = e.out[1]; out[2] = e.out[2];
	return true;
}

void HWDrawInfo::GetDynSpriteLight(AActor *thing, particle_t *particle, float *out)
{
	if (thing && !(thing->renderflags2 & RF2_NODYNAMICLIGHTING))
	{
		const bool cs = thing->ObjectFlags & OF_ClientSide;
		const FVector3 pos((float)thing->X(), (float)thing->Y(), (float)thing->Center());
		if (cs && HC_FxLightCached(thing, pos, out, false)) return;
		GetDynSpriteLight(thing, pos.X, pos.Y, pos.Z, thing->section, thing->Sector->PortalGroup, out);
		if (cs) HC_FxLightCached(thing, pos, out, true);
	}
	else if (particle && !(particle->flags & SPF_NODYNAMICLIGHTING))
	{
		const FVector3 pos((float)particle->Pos.X, (float)particle->Pos.Y, (float)particle->Pos.Z);
		if (HC_FxLightCached(particle, pos, out, false)) return;
		GetDynSpriteLight(NULL, pos.X, pos.Y, pos.Z, particle->subsector->section, particle->subsector->sector->PortalGroup, out);
		HC_FxLightCached(particle, pos, out, true);
	}
}

// static so that we build up a reserve (memory allocations stop)
// For multithread processing each worker thread needs its own copy, though.
static thread_local TArray<FDynamicLight*> addedLightsArray;

void hw_GetDynModelLight(AActor *self, FDynLightData &modellightdata)
{
	modellightdata.Clear();

	if (self)
	{
		auto &addedLights = addedLightsArray;	// avoid going through the thread local storage for each use.

		addedLights.Clear();

		float x = (float)self->X();
		float y = (float)self->Y();
		float z = (float)self->Center();
		float actorradius = (float)self->RenderRadius();
		float radiusSquared = actorradius * actorradius;
		dl_validcount++;

		BSPWalkCircle(self->Level, x, y, radiusSquared, [&](subsector_t *subsector) // Iterate through all subsectors potentially touched by actor
		{
			auto section = subsector->section;
			if (section->validcount == dl_validcount) return;	// already done from a previous subsector.

			if (self->Level->lightlists.flat_dlist.SSize() > subsector->section->Index())
			{
				TMap<FDynamicLight *, std::unique_ptr<FLightNode>>::Iterator it(self->Level->lightlists.flat_dlist[subsector->section->Index()]);
				TMap<FDynamicLight *, std::unique_ptr<FLightNode>>::Pair *pair;
				while (it.NextPair(pair))
				{ // check all lights touching a subsector
					auto node = pair->Value.get();
					if (!node) continue;
					FDynamicLight *light = node->lightsource;
					if (light->ShouldLightActor(self))
					{
						int group = subsector->sector->PortalGroup;
						DVector3 pos = light->PosRelative(group);
						float radius = (float)(light->GetRadius() + actorradius);
						double dx = pos.X - x;
						double dy = pos.Y - y;
						double dz = pos.Z - z;
						double distSquared = dx * dx + dy * dy + dz * dz;
						if (distSquared < radius * radius) // Light and actor touches
						{
							if (std::find(addedLights.begin(), addedLights.end(), light) == addedLights.end()) // Check if we already added this light from a different subsector
							{
								AddLightToList(modellightdata, group, light, true);
								addedLights.Push(light);
							}
						}
					}
				}
			}
		});
	}
}
