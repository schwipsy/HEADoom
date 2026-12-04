/*
** a_dynlight.cpp
**
** Implements actors representing dynamic lights (hardware independent)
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
** all functions marked with [TS] are licensed under
**
** Copyright 2003 Timothy Stump
**
** SPDX-License-Identifier: BSD-3-Clause
**
**---------------------------------------------------------------------------
**
*/

#include "c_dispatch.h"
#include "thingdef.h"
#include "r_utility.h"
#include "doomstat.h"
#include "serializer.h"
#include "g_levellocals.h"
#include "stats.h"
#include "p_effect.h"
#include "i_time.h"
#include "a_dynlight.h"
#include "actorinlines.h"
#include "memarena.h"

static FMemArena DynLightArena(sizeof(FDynamicLight) * 200);
static TArray<FDynamicLight*> FreeList;
static FCRandom randLight;

extern TArray<FLightDefaults *> StateLights;


//==========================================================================
//
//
//
//==========================================================================

static FDynamicLight *GetLight(FLevelLocals *Level)
{
	FDynamicLight *ret;
	if (FreeList.Size())
	{
		FreeList.Pop(ret);
	}
	else ret = (FDynamicLight*)DynLightArena.Alloc(sizeof(FDynamicLight));
	memset((void*)ret, 0, sizeof(*ret));
	ret = new(ret)FDynamicLight();
	ret->m_cycler.m_increment = true;
	ret->next = Level->lights;
	Level->lights = ret;
	if (ret->next) ret->next->prev = ret;
	ret->visibletoplayer = true;
	ret->mShadowmapIndex = 1024;
	ret->Level = Level;
	ret->Pos.X = -10000000;	// not a valid coordinate.
	return ret;
}


//==========================================================================
//
// Attaches a dynamic light descriptor to a dynamic light actor.
// Owned lights do not use this function.
//
//==========================================================================

void AttachLight(AActor *self)
{
	if(self->ObjectFlags & OF_EuthanizeMe) return;
	auto light = GetLight(self->Level);

	light->pSpotInnerAngle = &self->AngleVar(NAME_SpotInnerAngle);
	light->pSpotOuterAngle = &self->AngleVar(NAME_SpotOuterAngle);
	light->lightDefIntensity = 1.0;
	light->Yaw = self->Angles.Yaw;
	light->Pitch = self->Angles.Pitch;
	light->pLightFlags = (LightFlags*)&self->IntVar(NAME_lightflags);
	light->pArgs = self->args;
	light->specialf1 = DAngle::fromDeg(double(self->SpawnAngle)).Normalized360().Degrees();
	light->Sector = self->Sector;
	light->target = self;
	light->mShadowmapIndex = 1024;
	light->m_active = false;
	light->visibletoplayer = true;
	light->lighttype = (uint8_t)self->IntVar(NAME_lighttype);
	self->AttachedLights.Push(light);

	// Disable postponed processing of dynamic light because its setup has been completed by this function
	self->flags8 &= ~MF8_RECREATELIGHTS;
}

DEFINE_ACTION_FUNCTION_NATIVE(ADynamicLight, AttachLight, AttachLight)
{
	PARAM_SELF_PROLOGUE(AActor);
	AttachLight(self);
	return 0;
}

//==========================================================================
//
//
//
//==========================================================================

void ActivateLight(AActor *self)
{
	for (auto l : self->AttachedLights) l->Activate();
}

DEFINE_ACTION_FUNCTION_NATIVE(ADynamicLight, ActivateLight, ActivateLight)
{
	PARAM_SELF_PROLOGUE(AActor);
	ActivateLight(self);
	return 0;
}


//==========================================================================
//
//
//
//==========================================================================

void DeactivateLight(AActor *self)
{
	for (auto l : self->AttachedLights) l->Deactivate();
}

DEFINE_ACTION_FUNCTION_NATIVE(ADynamicLight, DeactivateLight, DeactivateLight)
{
	PARAM_SELF_PROLOGUE(AActor);
	DeactivateLight(self);
	return 0;
}

//==========================================================================
//
//
//
//==========================================================================

static void SetOffset(AActor *self, double x, double y, double z)
{
	for (auto l : self->AttachedLights)
	{
		l->SetOffset(DVector3(x, y, z));
	}
}

DEFINE_ACTION_FUNCTION_NATIVE(ADynamicLight, SetOffset, SetOffset)
{
	PARAM_SELF_PROLOGUE(AActor);
	PARAM_FLOAT(x);
	PARAM_FLOAT(y);
	PARAM_FLOAT(z);
	SetOffset(self, x, y, z);
	return 0;
}

//==========================================================================
//
//
//
//==========================================================================

void FDynamicLight::ReleaseLight()
{
	assert(prev != nullptr || this == Level->lights);
	if (prev != nullptr) prev->next = next;
	else Level->lights = next;
	if (next != nullptr) next->prev = prev;
	next = prev = nullptr;
	this->~FDynamicLight();
	FreeList.Push(this);
}


//==========================================================================
//
// [TS]
//
//==========================================================================
void FDynamicLight::Activate()
{
	m_active = true;
	m_currentRadius = float(GetIntensity());
	m_tickCount = 0;

	if (lighttype == PulseLight)
	{
		float pulseTime = float(specialf1 / TICRATE);

		m_lastUpdate = GetTimer();
		if (!swapped) m_cycler.SetParams(float(GetSecondaryIntensity()), float(GetIntensity()), pulseTime);
		else m_cycler.SetParams(float(GetIntensity()), float(GetSecondaryIntensity()), pulseTime);
		m_cycler.ShouldCycle(true);
		m_cycler.SetCycleType(CYCLE_Sin);
		m_currentRadius = float(m_cycler.GetVal());
	}
	if (m_currentRadius <= 0) m_currentRadius = 1;
}


//==========================================================================
//
// [TS]
//
//==========================================================================
void FDynamicLight::Tick()
{
	if (!target)
	{
		// How did we get here? :?
		UnlinkLight();
		ReleaseLight();
		return;
	}

	if (owned)
	{
		if (!target->state || !target->ShouldRenderLocally())
		{
			Deactivate();
			return;
		}
		if (target->flags & MF_UNMORPHED)
		{
			m_active = false;
			return;
		}
		visibletoplayer = target->IsVisibleToPlayer();	// cache this value for the renderer to speed up calculations.
	}

	// Don't bother if the light won't be shown
	if (!IsActive()) return;

	// I am doing this with a type field so that I can dynamically alter the type of light
	// without having to create or maintain multiple objects.
	switch(lighttype)
	{
	case PulseLight:
	{
		const int timer = GetTimer();
		float diff = (timer - m_lastUpdate) / (float)TICRATE;

		m_lastUpdate = timer;
		m_cycler.Update(diff);
		m_currentRadius = float(m_cycler.GetVal());
		break;
	}

	case FlickerLight:
	{
		int rnd = randLight(360);
		m_currentRadius = float((rnd < int(specialf1))? GetIntensity() : GetSecondaryIntensity());
		break;
	}

	case RandomFlickerLight:
	{
		int flickerRange = GetSecondaryIntensity() - GetIntensity();
		float amt = randLight() / 255.f;

		if (m_tickCount > specialf1)
		{
			m_tickCount = 0;
		}
		if (m_tickCount++ == 0 || m_currentRadius > GetSecondaryIntensity())
		{
			m_currentRadius = float(GetIntensity() + (amt * flickerRange));
		}
		break;
	}

#if 0
	// These need some more work elsewhere
	case ColorFlickerLight:
	{
		int rnd = randLight();
		float pct = specialf1/360.f;

		m_currentRadius = m_Radius[rnd >= pct * 255];
		break;
	}

	case RandomColorFlickerLight:
	{
		int flickerRange = GetSecondaryIntensity() - GetIntensity();
		float amt = randLight() / 255.f;

		m_tickCount++;

		if (m_tickCount > specialf1)
		{
			m_currentRadius = GetIntensity() + (amt * flickerRange);
			m_tickCount = 0;
		}
		break;
	}
#endif

	case SectorLight:
	{
		float intensity;
		float scale = GetIntensity() / 8.f;

		if (scale == 0.f) scale = 1.f;

		intensity = Sector? Sector->lightlevel * scale : 0;
		intensity = clamp<float>(intensity, 0.f, 255.f);

		m_currentRadius = intensity;
		break;
	}

	case PointLight:
		m_currentRadius = float(GetIntensity());
		break;
	}
	if (m_currentRadius <= 0) m_currentRadius = 1;
	UpdateLocation();
}




CVAR(Bool, r_extralights, false, CVAR_ARCHIVE)
// Brightness and reach of every dynamic light, for more contrast between lit spots and shadow (1 = as defined).
// Size also changes which surfaces each light touches (lights relink on the next tic).
float hc_lightint_f = 1.f, hc_lightsize_f = 1.f;
CUSTOM_CVAR(Float, hc_light_intensity, 1.2f, CVAR_ARCHIVE)
{
	if (self < 0.f) self = 0.f; else if (self > 4.f) self = 4.f; else hc_lightint_f = self;
}
CUSTOM_CVAR(Float, hc_light_size, 1.2f, CVAR_ARCHIVE)
{
	if (self < 0.25f) self = 0.25f; else if (self > 4.f) self = 4.f; else hc_lightsize_f = self;
}
EXTERN_CVAR(Bool, gl_light_shadowmap_doors)	// doom_aabbtree.cpp
extern int hc_lightdoorsgen;
static double HC_SecZ(const sector_t *s) { return s->floorplane.fD() * 3.0 + s->ceilingplane.fD(); }
// stat hclights: light relinks per second (a relink walks the BSP and redoes the light's touch lists)
static TMap<FName, int> hc_relinkByClass;	// test tool hclightowners
static int hc_lightrelinks, hc_lightrelinksShown, hc_relinkWhy[4], hc_relinkWhyShown[4];
static uint64_t hc_lightrelinksAt;
ADD_STAT(hclights)
{
	const uint64_t now = I_msTime();
	if (now - hc_lightrelinksAt >= 1000) { hc_lightrelinksShown = hc_lightrelinks; hc_lightrelinks = 0; for (int i = 0; i < 4; i++) { hc_relinkWhyShown[i] = hc_relinkWhy[i]; hc_relinkWhy[i] = 0; } hc_lightrelinksAt = now; }
	int all = 0, active = 0, owned = 0, seen = 0, mapped = 0, walls = 0, flats = 0;
	for (auto l = primaryLevel->lights; l; l = l->next)
	{
		all++;
		if (!l->IsActive()) continue;
		active++; owned += l->owned; seen += l->visibletoplayer; mapped += l->shadowmapped;
		walls += l->touchlists.wall_tlist.Size(); flats += l->touchlists.flat_tlist.Size();
	}
	int parts = 0, things = 0;
	for (auto i = primaryLevel->ActiveParticles; i != NO_PARTICLE && parts < 100000; i = primaryLevel->Particles[i].tnext) parts++;
	for (auto &sec : primaryLevel->sectors) for (auto t = sec.thinglist; t; t = t->snext) things++;
	FString out;
	out.AppendFormat("particles=%d things in sectors=%d\n", parts, things);
	out.AppendFormat("lights=%d active=%d attached=%d visible=%d shadowmapped=%d | lit walls=%d flats=%d | relinks/s=%d (moved %d, size %d, gen %d, heights %d)",
		all, active, owned, seen, mapped, walls, flats, hc_lightrelinksShown, hc_relinkWhyShown[0], hc_relinkWhyShown[1], hc_relinkWhyShown[2], hc_relinkWhyShown[3]);
	return out;
}

// test tool: hclightowners lists the classes that own lights, with how many and how many move
CCMD(hclightowners)
{
	TMap<FName, int> all, moving;
	auto add = [](TMap<FName, int> &m, FName n) { if (auto c = m.CheckKey(n)) (*c)++; else m.Insert(n, 1); };
	for (auto l = primaryLevel->lights; l; l = l->next)
	{
		FName n = l->target ? l->target->GetClass()->TypeName : NAME_None;
		add(all, n);
		if (l->target && !l->target->Vel.isZero()) add(moving, n);
	}
	TMap<FName, int>::Iterator it(all);
	TMap<FName, int>::Pair *pair;
	while (it.NextPair(pair)) { auto m = moving.CheckKey(pair->Key); auto r = hc_relinkByClass.CheckKey(pair->Key); Printf("LIGHTOWNER %s %d moving %d relinks %d\n", pair->Key.GetChars(), pair->Value, m ? *m : 0, r ? *r : 0); }
	hc_relinkByClass.Clear();
}

// HEADoom: a two-sided line whose opening is shut (closed door) stops light like a one-sided wall: the light does not
// spread past it and it counts as a wall for shadow maps. Lights relink while a sector they touch or are stopped by
// moves (checked every 4th tic, staggered per light), so light spills in as soon as a door opens.
static bool HC_LineShut(const line_t *l)
{
	if (!gl_light_shadowmap_doors || !l || !l->backsector || l->frontsector == l->backsector) return false;
	auto shut = [&](const DVector2 &p)
	{
		return min(l->frontsector->ceilingplane.ZatPoint(p), l->backsector->ceilingplane.ZatPoint(p))
			<= max(l->frontsector->floorplane.ZatPoint(p), l->backsector->floorplane.ZatPoint(p));
	};
	return shut(l->v1->fPos()) && shut(l->v2->fPos());
}
static bool HC_SectorMoving(sector_t *s) { return s && (s->floordata || s->ceilingdata); }
// floors or ceilings differ across the line: it can shadow by height (shadowmap.fp), so the light needs the shadow map
static bool HC_LineStep(const line_t *l)
{
	if (!gl_light_shadowmap_doors || !l || !l->backsector) return false;
	auto f = l->frontsector, b = l->backsector;
	for (auto *v : { l->v1, l->v2 })
	{
		const DVector2 p = v->fPos();
		if (fabs(f->floorplane.ZatPoint(p) - b->floorplane.ZatPoint(p)) > 0.5 || fabs(f->ceilingplane.ZatPoint(p) - b->ceilingplane.ZatPoint(p)) > 0.5) return true;
	}
	return false;
}

//==========================================================================
//
//
//
//==========================================================================
void FDynamicLight::UpdateLocation()
{
	double oldx= X();
	double oldy= Y();
	float oldradius = radius;

	if (IsActive())
	{
		AActor *target = this->target;	// perform the read barrier only once.

		// Offset is calculated in relation to the owning actor.
		DAngle angle = target->Angles.Yaw;
		double s = angle.Sin();
		double c = angle.Cos();
		if (IsSpot())
		{
			Yaw = angle;
			if (!explicitpitch)
				Pitch = target->Angles.Pitch;
		}

		Pos = target->Vec3Offset(m_off.X * c + m_off.Y * s, m_off.X * s - m_off.Y * c, m_off.Z + target->GetBobOffset());
		Sector = target->subsector->sector;	// Get the render sector. target->Sector is the sector according to play logic.

		if (!(target->flags5 & MF5_NOINTERACTION))
		{
			// Some z-coordinate fudging to prevent the light from getting too close to the floor or ceiling planes. With proper attenuation this would render them invisible.
			// A distance of 5 is needed so that the light's effect doesn't become too small.
			// [SP] don't do this if +NOINTERACTION is set, since the object can fly right through floors and ceilings with that flag
			if (Z() < target->floorz + 5.) Pos.Z = target->floorz + 5.;
			else if (Z() > target->ceilingz - 5.) Pos.Z = target->ceilingz - 5.;
		}

		// The radius being used here is always the maximum possible with the
		// current settings. This avoids constant relinking of flickering lights

		float intensity;

		if (lighttype == FlickerLight || lighttype == RandomFlickerLight || lighttype == PulseLight)
		{
			intensity = float(max(GetIntensity(), GetSecondaryIntensity()));
		}
		else
		{
			intensity = m_currentRadius;
		}
		radius = intensity * 2.0f;
		if (radius < m_currentRadius * 2) radius = m_currentRadius * 2;
		radius *= hc_lightsize_f;

		// Fast lights skip shadows; lights faster than the fastest tracer (150) and, with
		// r_extralights off, tracer lights are dropped (radius 0 unlinks them).
		const double speed = target->Vel.Length();
		fastmoving = speed > 30.;
		static const FName nTracer("_ZTracer"), nTracerSmall("_ZTracerSmall");
		if (speed > 150. || (!r_extralights && (target->IsKindOf(nTracer) || target->IsKindOf(nTracerSmall)))) radius = 0;

		bool relink = X() != oldx || Y() != oldy || radius != oldradius;
		if (relink) hc_relinkWhy[(X() != oldx || Y() != oldy) ? 0 : 1]++;
		if (!relink && hcDoorsGen != hc_lightdoorsgen) { relink = true; hc_relinkWhy[2]++; }
		// Relink when a touched or door sector actually changed height since the last check. Before 2026-12-01 any sector
		// with a mover attached counted, so after a fight (doors held open, blocked doors, rubble movers that wait) lights
		// relinked every 4 tics for good: 55 vs 78 fps in the owner's performancespot.
		auto heightSig = [&]()
		{
			double sig = 0;
			for (int i = 0; i < touchlists.flat_tlist.SSize(); i++)
				if (touchlists.flat_tlist[i]) sig += HC_SecZ(touchlists.flat_tlist[i]->sector) * (1 + (i & 7));
			for (unsigned i = 0; i < hcDoors.Size(); i++) sig += HC_SecZ(hcDoors[i]) * (9 + (i & 7));
			return sig;
		};
		if (!relink && gl_light_shadowmap_doors && ((uintptr_t(this) >> 6) + Level->maptime) % 4 == 0)
		{
			const bool moving = heightSig() != hcHeightSig;
			relink = moving || hcSectorsMoved;	// once more after it stops
			if (relink) hc_relinkWhy[3]++;
			hcSectorsMoved = moving;
		}
		if (relink)
		{
			//Update the light lists
			LinkLight();
			hc_lightrelinks++;
			if (target) { FName n = target->GetClass()->TypeName; if (auto c = hc_relinkByClass.CheckKey(n)) (*c)++; else hc_relinkByClass.Insert(n, 1); }
			if (gl_light_shadowmap_doors) hcHeightSig = heightSig();
		}
	}
}

//=============================================================================
//
// Attempts to emplace the light node in the TMap
//
//=============================================================================


int FSection::Index() const
{
	return int(this - &sector->Level->sections.allSections[0]);
}

void FDynamicLight::AddLightNode(FSection *section, side_t *sidedef)
{
	if (section)
	{
		if(Level->lightlists.flat_dlist.SSize() <= section->Index())
		{
			Level->lightlists.flat_dlist.Resize(section->Index() + 1);
		}

		auto &flatLightList = Level->lightlists.flat_dlist[section->Index()];

		if (!flatLightList.CheckKey(this))
		{
			FLightNode * node = new FLightNode;
			node->lightsource = this;

			flatLightList.TryEmplace(this, node);
			touchlists.flat_tlist.SortedAddUnique(section);
		}
	}
	else if (sidedef)
	{
		if(Level->lightlists.wall_dlist.SSize() <= sidedef->Index())
		{
			Level->lightlists.wall_dlist.Resize(sidedef->Index() + 1);
		}

		auto &wallLightList = Level->lightlists.wall_dlist[sidedef->Index()];

		if (!wallLightList.CheckKey(this))
		{
			FLightNode * node = new FLightNode;
			node->lightsource = this;

			wallLightList.TryEmplace(this, node);
			touchlists.wall_tlist.SortedAddUnique(sidedef);
		}
	}
}




//==========================================================================
//
// Gets the light's distance to a line
//
//==========================================================================

double FDynamicLight::DistToSeg(const DVector3 &pos, vertex_t *start, vertex_t *end)
{
	double u, px, py;

	double seg_dx = end->fX() - start->fX();
	double seg_dy = end->fY() - start->fY();
	double seg_length_sq = seg_dx * seg_dx + seg_dy * seg_dy;

	u = (((pos.X - start->fX()) * seg_dx) + (pos.Y - start->fY()) * seg_dy) / seg_length_sq;
	if (u < 0.) u = 0.; // clamp the test point to the line segment
	else if (u > 1.) u = 1.;

	px = start->fX() + (u * seg_dx);
	py = start->fY() + (u * seg_dy);

	px -= pos.X;
	py -= pos.Y;

	return (px*px) + (py*py);
}


//==========================================================================
//
// Collect all touched sidedefs and subsectors
// to sidedefs and sector parts.
//
//==========================================================================
struct LightLinkEntry
{
	FSection *sect;
	DVector3 pos;
};
static TArray<LightLinkEntry> collected_ss;

void FDynamicLight::CollectWithinRadius(const DVector3 &opos, FSection *section, float radius)
{
	if (!section) return;
	collected_ss.Clear();
	collected_ss.Push({ section, opos });
	section->validcount = dl_validcount;

	bool hitonesidedback = false;
	for (unsigned i = 0; i < collected_ss.Size(); i++)
	{
		auto pos = collected_ss[i].pos;
		section = collected_ss[i].sect;

		AddLightNode(section, NULL);


		auto processSide = [&](side_t *sidedef, const vertex_t *v1, const vertex_t *v2)
		{
			auto linedef = sidedef->linedef;
			if (linedef && linedef->validcount != ::validcount)
			{
				// light is in front of the seg
				if ((pos.Y - v1->fY()) * (v2->fX() - v1->fX()) + (v1->fX() - pos.X) * (v2->fY() - v1->fY()) <= 0)
				{
					linedef->validcount = ::validcount;

					AddLightNode(NULL, sidedef);
				}
				else if (linedef->sidedef[0] == sidedef && linedef->sidedef[1] == nullptr)
				{
					hitonesidedback = true;
				}
			}
			if (linedef)
			{
				FLinePortal *port = linedef->getPortal();
				if (port && port->mType == PORTT_LINKED)
				{
					line_t *other = port->mDestination;
					if (other->validcount != ::validcount)
					{
						subsector_t *othersub = Level->PointInRenderSubsector(other->v1->fPos() + other->Delta() / 2);
						FSection *othersect = othersub->section;
						if (othersect->validcount != ::validcount)
						{
							othersect->validcount = ::validcount;
							collected_ss.Push({ othersect, PosRelative(other->frontsector->PortalGroup) });
						}
					}
				}
			}
		};

		for (auto &segment : section->segments)
		{
			// check distance from x/y to seg and if within radius add this seg and, if present the opposing subsector (lather/rinse/repeat)
			// If out of range we do not need to bother with this seg.
			if (DistToSeg(pos, segment.start, segment.end) <= radius)
			{
				auto sidedef = segment.sidedef;
				if (sidedef)
				{
					processSide(sidedef, segment.start, segment.end);
				}

				auto partner = segment.partner;
				if (partner && sidedef && HC_LineShut(sidedef->linedef))	// closed door: a wall for this light
				{
					hitonesidedback = true;
					auto ld = sidedef->linedef;
					sector_t *far = ld->frontsector == section->sector ? ld->backsector : ld->frontsector;
					if (hcDoors.Find(far) == hcDoors.Size()) { hcDoors.Push(far); hcDoorZ.Push(HC_SecZ(far)); }
					partner = nullptr;
				}
				if (partner && !hitonesidedback && sidedef && HC_LineStep(sidedef->linedef)) hitonesidedback = true;
				if (partner)
				{
					FSection *sect = partner->section;
					if (sect != nullptr && sect->validcount != dl_validcount)
					{
						sect->validcount = dl_validcount;
						collected_ss.Push({ sect, pos });
					}
				}
			}
		}
		for (auto side : section->sides)
		{
			auto v1 = side->V1(), v2 = side->V2();
			if (DistToSeg(pos, v1, v2) <= radius)
			{
				processSide(side, v1, v2);
			}
		}
		sector_t *sec = section->sector;
		if (!sec->PortalBlocksSight(sector_t::ceiling))
		{
			line_t *other = section->segments[0].sidedef->linedef;
			if (sec->GetPortalPlaneZ(sector_t::ceiling) < Z() + radius)
			{
				// Seed the far side right across from the light, so the spread starts where the light is.
				// Fall back to the line midpoint when that point is not under/over the portal.
				subsector_t *othersub = Level->PointInRenderSubsector(pos.XY() + sec->GetPortalDisplacement(sector_t::ceiling));
				if (othersub->sector->PortalBlocksSight(sector_t::floor))
				{
					DVector2 refpos = other->v1->fPos() + other->Delta() / 2 + sec->GetPortalDisplacement(sector_t::ceiling);
					othersub = Level->PointInRenderSubsector(refpos);
				}
				FSection *othersect = othersub->section;
				if (othersect->validcount != dl_validcount)
				{
					othersect->validcount = dl_validcount;
					collected_ss.Push({ othersect, PosRelative(othersub->sector->PortalGroup) });
				}
			}
		}
		if (!sec->PortalBlocksSight(sector_t::floor))
		{
			line_t *other = section->segments[0].sidedef->linedef;
			if (sec->GetPortalPlaneZ(sector_t::floor) > Z() - radius)
			{
				// Seed the far side right across from the light, so the spread starts where the light is.
				// Fall back to the line midpoint when that point is not under/over the portal.
				subsector_t *othersub = Level->PointInRenderSubsector(pos.XY() + sec->GetPortalDisplacement(sector_t::floor));
				if (othersub->sector->PortalBlocksSight(sector_t::ceiling))
				{
					DVector2 refpos = other->v1->fPos() + other->Delta() / 2 + sec->GetPortalDisplacement(sector_t::floor);
					othersub = Level->PointInRenderSubsector(refpos);
				}
				FSection *othersect = othersub->section;
				if (othersect->validcount != dl_validcount)
				{
					othersect->validcount = dl_validcount;
					collected_ss.Push({ othersect, PosRelative(othersub->sector->PortalGroup) });
				}
			}
		}
	}
	shadowmapped = hitonesidedback && !DontShadowmap() && !fastmoving;
}

//==========================================================================
//
// Link the light into the world
//
//==========================================================================

void FDynamicLight::LinkLight()
{
	UnlinkLight();
	hcDoors.Clear();
	hcDoorZ.Clear();
	hcDoorsGen = hc_lightdoorsgen;
	if (radius>0)
	{
		// passing in radius*radius allows us to do a distance check without any calls to sqrt
		FSection *sect = Level->PointInRenderSubsector(Pos)->section;

		dl_validcount++;
		::validcount++;
		CollectWithinRadius(Pos, sect, float(radius*radius));

	}
}


//==========================================================================
//
// Deletes the link lists
//
//==========================================================================
void FDynamicLight::UnlinkLight()
{

	for(int i = 0; i < touchlists.wall_tlist.SSize(); i++)
	{
		auto sidedef = touchlists.wall_tlist[i];
		if (!sidedef) continue;

		if(Level->lightlists.wall_dlist.SSize() > sidedef->Index())
		{
			Level->lightlists.wall_dlist[sidedef->Index()].Remove(this);
		}
	}

	for(int i = 0; i < touchlists.flat_tlist.SSize(); i++)
	{
		auto sec = touchlists.flat_tlist[i];
		if (!sec) continue;

		if(Level->lightlists.flat_dlist.SSize() > sec->Index())
		{
			Level->lightlists.flat_dlist[sec->Index()].Remove(this);
		}
	}

	touchlists.flat_tlist.Clear();
	touchlists.wall_tlist.Clear();

	shadowmapped = false;
}

//==========================================================================
//
//
//
//==========================================================================

void AActor::AttachLight(unsigned int count, const FLightDefaults *lightdef)
{
	if(ObjectFlags & OF_EuthanizeMe) return;

	FDynamicLight *light;

	if (count < AttachedLights.Size())
	{
		light = AttachedLights[count];
		assert(light != nullptr);
	}
	else
	{
		light = GetLight(Level);
		light->SetActor(this, true);
		AttachedLights.Push(light);
	}
	lightdef->ApplyProperties(light);
	light->UpdateLocation();
}

//==========================================================================
//
// per-state light adjustment
//
//==========================================================================

void AActor::SetDynamicLights()
{
	TArray<FInternalLightAssociation *> & LightAssociations = GetInfo()->LightAssociations;
	unsigned int count = 0;

	if (state == nullptr) return;

	for (const auto def : UserLights)
	{
		AttachLight(count++, def);
	}

	for (const auto asso : LightAssociations)
	{
		if (asso->Sprite() == sprite && (asso->Frame() == frame || asso->Frame() == -1))
		{
			AttachLight(count++, asso->Light());
		}
	}
	if (count == 0 && state->Light > 0)
	{
		for(int i= state->Light; StateLights[i] != nullptr; i++)
		{
			if (StateLights[i] != (FLightDefaults*)-1)
			{
				AttachLight(count++, StateLights[i]);
			}
		}
	}

	for(;count<AttachedLights.Size();count++)
	{
		AttachedLights[count]->Deactivate();
	}
}

//==========================================================================
//
//
//
//==========================================================================

void AActor::DeleteAttachedLights()
{
	for (auto l : AttachedLights)
	{
		l->UnlinkLight();
		l->ReleaseLight();
	}
	AttachedLights.Clear();
}

//==========================================================================
//
//
//
//==========================================================================
extern TDeletingArray<FLightDefaults *> LightDefaults;

unsigned FindUserLight(AActor *self, FName id, bool create = false)
{
	for (unsigned i = 0; i < self->UserLights.Size(); i++ )
	{
		if (self->UserLights[i]->GetName() == id) return i;
	}
	if (create)
	{
		auto li = new FLightDefaults(id);
		return self->UserLights.Push(li);
	}
	return ~0u;
}

//==========================================================================
//
//
//
//==========================================================================

int AttachLightDef(AActor *self, int _lightid, int _lightname)
{
	if(self->ObjectFlags & OF_EuthanizeMe) return 0;

	FName lightid = FName(ENamedName(_lightid));
	FName lightname = FName(ENamedName(_lightname));

	// Todo: Optimize. This may be too slow.
	auto lightdef = LightDefaults.FindEx([=](const auto &a) {
		return a->GetName() == lightname;
	});
	if (lightdef < LightDefaults.Size())
	{
		auto userlight = self->UserLights[FindUserLight(self, lightid, true)];
		userlight->CopyFrom(*LightDefaults[lightdef]);
		self->flags8 |= MF8_RECREATELIGHTS;
		self->Level->flags3 |= LEVEL3_LIGHTCREATED;
		return 1;
	}
	return 0;
}

DEFINE_ACTION_FUNCTION_NATIVE(AActor, A_AttachLightDef, AttachLightDef)
{
	PARAM_SELF_PROLOGUE(AActor);
	PARAM_NAME(lightid);
	PARAM_NAME(lightname);
	ACTION_RETURN_BOOL(AttachLightDef(self, lightid.GetIndex(), lightname.GetIndex()));
}

//==========================================================================
//
//
//
//==========================================================================

int AttachLightDirect(AActor *self, int _lightid, int type, int color, int radius1, int radius2, int flags, double ofs_x, double ofs_y, double ofs_z, double param, double spoti, double spoto, double spotp, double intensity)
{
	if(self->ObjectFlags & OF_EuthanizeMe) return 0;

	FName lightid = FName(ENamedName(_lightid));
	auto userlight = self->UserLights[FindUserLight(self, lightid, true)];
	userlight->SetType(ELightType(type));
	userlight->SetArg(LIGHT_RED, RPART(color));
	userlight->SetArg(LIGHT_GREEN, GPART(color));
	userlight->SetArg(LIGHT_BLUE, BPART(color));
	userlight->SetArg(LIGHT_INTENSITY, radius1);
	userlight->SetArg(LIGHT_SECONDARY_INTENSITY, radius2);
	userlight->SetFlags(LightFlags::FromInt(flags));
	float of[] = { float(ofs_x), float(ofs_z), float(ofs_y)};
	userlight->SetOffset(of);
	userlight->SetParameter(type == PulseLight? param*TICRATE : param*360.);
	userlight->SetSpotInnerAngle(spoti);
	userlight->SetSpotOuterAngle(spoto);
	userlight->SetLightDefIntensity(intensity);
	if (spotp >= -90. && spotp <= 90.)
	{
		userlight->SetSpotPitch(spotp);
	}
	else
	{
		userlight->UnsetSpotPitch();
	}
	self->flags8 |= MF8_RECREATELIGHTS;
	self->Level->flags3 |= LEVEL3_LIGHTCREATED;
	return 1;
}

DEFINE_ACTION_FUNCTION_NATIVE(AActor, A_AttachLight, AttachLightDirect)
{
	PARAM_SELF_PROLOGUE(AActor);
	PARAM_NAME(lightid);
	PARAM_INT(type);
	PARAM_INT(color);
	PARAM_INT(radius1);
	PARAM_INT(radius2);
	PARAM_INT(flags);
	PARAM_FLOAT(ofs_x);
	PARAM_FLOAT(ofs_y);
	PARAM_FLOAT(ofs_z);
	PARAM_FLOAT(parami);
	PARAM_FLOAT(spoti);
	PARAM_FLOAT(spoto);
	PARAM_FLOAT(spotp);
	PARAM_FLOAT(intensity);
	ACTION_RETURN_BOOL(AttachLightDirect(self, lightid.GetIndex(), type, color, radius1, radius2, flags, ofs_x, ofs_y, ofs_z, parami, spoti, spoto, spotp, intensity));
}

//==========================================================================
//
//
//
//==========================================================================

int RemoveLight(AActor *self, int _lightid)
{
	FName lightid = FName(ENamedName(_lightid));
	auto userlight = FindUserLight(self, lightid, false);
	if (userlight < self->UserLights.Size())
	{
		delete self->UserLights[userlight];
		self->UserLights.Delete(userlight);
		self->flags8 |= MF8_RECREATELIGHTS;
		self->Level->flags3 |= LEVEL3_LIGHTCREATED;
		return 1;
	}
	return 0;
}

//==========================================================================
//
// GetDefLight: the index-th light the actor's current frame would have from
// its definitions (GLDEFS, A_AttachLight), even with dynamic lights off,
// when no light is created. Same order as SetDynamicLights.
// Returns color, radius (0 = none or subtractive), offset x/y/z (actor space).
//
//==========================================================================

static FLightDefaults *GetDefLight(AActor *self, int index)
{
	if (self->state == nullptr || index < 0) return nullptr;
	int count = 0;
	for (const auto def : self->UserLights) if (count++ == index) return def;
	for (const auto asso : self->GetInfo()->LightAssociations)
	{
		if (asso->Sprite() == self->sprite && (asso->Frame() == self->frame || asso->Frame() == -1))
		{
			if (count++ == index) return const_cast<FLightDefaults *>(asso->Light());
		}
	}
	if (count == 0 && self->state->Light > 0)
	{
		for (int i = self->state->Light; StateLights[i] != nullptr; i++)
		{
			if (StateLights[i] != (FLightDefaults*)-1 && count++ == index) return StateLights[i];
		}
	}
	return nullptr;
}

// HEADoom fake lights: the lights the renderer uses to brighten sprites near them
// (6 floats each: light x, y, z, reach, brightness 0-1, rgb packed as 0xRRGGBB). Filled by fakelights.zc (SendGlows).
TArray<float> HC_FakeGlows;
int HC_FakeGlowsGen;	// bumped on every change: FakeLightAdd (hw_sprites.cpp) rebuilds its lookup grid

DEFINE_ACTION_FUNCTION(AActor, SetFakeGlows)
{
	PARAM_PROLOGUE;
	PARAM_POINTER(data, TArray<double>);
	HC_FakeGlows.Resize(data->Size() / 6 * 6);
	for (unsigned i = 0; i < HC_FakeGlows.Size(); i++) HC_FakeGlows[i] = (float)(*data)[i];
	HC_FakeGlowsGen++;
	return 0;
}

// the glow object behind each HC_FakeGlows entry; only used as a key into HC_FakeLinks (never dereferenced)
TArray<DObject *> HC_FakeGlowObjs;

DEFINE_ACTION_FUNCTION(AActor, SetFakeGlowObjects)
{
	PARAM_PROLOGUE;
	PARAM_POINTER(glows, TArray<DObject *>);
	HC_FakeGlowObjs = *glows;
	return 0;
}

// HEADoom light shadows (shadowlights.zc, separate from fake lights): x, y, z, radius per light.
// Sprite shadows near one of them stretch away from it (hw_sprites.cpp, LightShadow).
TArray<float> HC_ShadowLights;

DEFINE_ACTION_FUNCTION(AActor, SetShadowLights)
{
	PARAM_PROLOGUE;
	PARAM_POINTER(data, TArray<double>);
	HC_ShadowLights.Resize(data->Size() / 4 * 4);
	for (unsigned i = 0; i < HC_ShadowLights.Size(); i++) HC_ShadowLights[i] = (float)(*data)[i];
	return 0;
}

// HEADoom fake lights: each glow (HC_FakeLight actor or wall decal) -> the light it came from, so it follows that
// light as a dynamic light would: off when the owner's frame has no light, flickering or pulsing with its type.
// Filled by fakelights.zc (LinkFakeLight), read by the renderer. Not saved: the glows are rebuilt on load.
// HEADoom: tic/type/r1/r2/param/val cache what HC_FakeLightNow read from the light this tic (it runs per glow per
// frame: a hash lookup, a field lookup by name, a walk of the light associations). Play state does not change
// between two frames of one tic, so the result is the same; only a pulse is recomputed, for the frame's ticfrac.
// Threads: wall-glow decals are processed on the render worker, floor glows on the main thread; an entry is only
// ever written by one of them (different keys), and links are only added or removed by the playsim.
struct HC_FakeLink { TObjPtr<AActor*> src; int idx; float baserad; int tic = INT_MIN; int type = 0; double r1 = 0, r2 = 0, param = 0; float val = 1.f; };
static TMap<DObject *, HC_FakeLink> HC_FakeLinks;

DEFINE_ACTION_FUNCTION(AActor, LinkFakeLight)
{
	PARAM_PROLOGUE;
	PARAM_OBJECT(glow, DObject);
	PARAM_OBJECT(src, AActor);
	PARAM_INT(idx);
	PARAM_FLOAT(baserad);
	if (!glow) HC_FakeLinks.Clear();	// null: drop them all (glows rebuilt)
	else if (!src) HC_FakeLinks.Remove(glow);
	else { auto &l = HC_FakeLinks[glow]; l.src = src; l.idx = idx; l.baserad = float(baserad); l.tic = INT_MIN; }
	return 0;
}

static uint32_t HC_Hash(uint32_t a, uint32_t b)	// clientside noise, same for every glow of a light in one tic
{
	uint32_t h = a * 0x9E3779B1u ^ (b + 0x7F4A7C15u + (a << 6) + (a >> 2));
	h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12; h *= 0x297A2D39u; h ^= h >> 15;
	return h;
}

// how bright the glow is now, as a share of what it was built with (1 = unchanged, 0 = light off)
// shortcut: color pulse/flicker types and sector lights keep their built brightness
float HC_FakeLightNow(DObject *glow, double ticfrac)
{
	auto l = HC_FakeLinks.CheckKey(glow);
	if (!l || l->baserad <= 0) return 1.f;
	AActor *src = l->src.Get();
	if (!src) return 1.f;
	const int tic = src->Level->maptime;
	if (l->tic == tic && l->type != PulseLight) return l->val;
	int type; double param, r1, r2;
	if (l->tic == tic) { type = l->type; r1 = l->r1; r2 = l->r2; param = l->param; }	// a pulse: same light, new ticfrac
	else if (l->idx < 0)	// a map-placed light actor: type in lighttype, sizes in args, parameter in its angle (AttachLight)
	{
		if (src->flags2 & MF2_DORMANT) { l->tic = tic; l->type = -1; l->val = 0.f; return 0.f; }
		type = src->IntVar(NAME_lighttype);
		r1 = src->args[LIGHT_INTENSITY]; r2 = src->args[LIGHT_SECONDARY_INTENSITY];
		param = DAngle::fromDeg(double(src->SpawnAngle)).Normalized360().Degrees();
	}
	else
	{
		auto def = GetDefLight(src, l->idx);
		if (!def || (def->GetFlags() & LF_SUBTRACTIVE)) { l->tic = tic; l->type = -1; l->val = 0.f; return 0.f; }
		type = def->GetType(); param = def->GetParameter();
		r1 = def->GetArg(LIGHT_INTENSITY); r2 = def->GetArg(LIGHT_SECONDARY_INTENSITY);
	}
	l->tic = tic; l->type = type; l->r1 = r1; l->r2 = r2; l->param = param;
	const uint32_t key = uint32_t(uintptr_t(src) >> 4) ^ uint32_t(l->idx * 7919);
	double r = r1;
	switch (type)	// same rules as FDynamicLight::Tick
	{
	case FlickerLight: r = int(HC_Hash(key, tic) % 360) < int(param) ? r1 : r2; break;
	case RandomFlickerLight: r = r1 + (r2 - r1) * (HC_Hash(key, tic / (max(int(param), 0) + 1)) & 255) / 255.; break;
	case PulseLight:
	{
		const double period = max(param / TICRATE, 0.05), t = (tic + ticfrac) / TICRATE;
		r = r1 + (r2 - r1) * 0.5 * (1 - cos(2 * M_PI * t / period));
		break;
	}
	default: break;
	}
	// a dynamic light that shrinks loses reach and brightness at once (90 -> 10 lights almost nothing), so below its
	// built size the glow fades with the square; above it, brighter (shortcut: the glow does not grow)
	const double f = r / l->baserad;
	return l->val = float(f < 1 ? f * f : min(f, 2.));
}

DEFINE_ACTION_FUNCTION(AActor, GetDefLight)
{
	PARAM_SELF_PROLOGUE(AActor);
	PARAM_INT(index);
	auto def = GetDefLight(self, index);
	int col = 0, radius = 0;
	DVector3 ofs(0, 0, 0);
	if (def && !(def->GetFlags() & LF_SUBTRACTIVE))
	{
		col = (def->GetArg(LIGHT_RED) << 16) | (def->GetArg(LIGHT_GREEN) << 8) | def->GetArg(LIGHT_BLUE);
		radius = def->GetArg(LIGHT_INTENSITY);
		ofs = def->GetOffset();
	}
	if (numret > 0) ret[0].SetInt(col);
	if (numret > 1) ret[1].SetInt(radius);
	if (numret > 2) ret[2].SetFloat(ofs.X);
	if (numret > 3) ret[3].SetFloat(ofs.Y);
	if (numret > 4) ret[4].SetFloat(ofs.Z);
	return min(numret, 5);
}

DEFINE_ACTION_FUNCTION_NATIVE(AActor, A_RemoveLight, RemoveLight)
{
	PARAM_SELF_PROLOGUE(AActor);
	PARAM_NAME(lightid);
	ACTION_RETURN_BOOL(RemoveLight(self, lightid.GetIndex()));
}


//==========================================================================
//
//
//
//==========================================================================

//==========================================================================
//
// This is called before saving the game
//
//==========================================================================

void FLevelLocals::DeleteAllAttachedLights()
{
	auto it = GetThinkerIterator<AActor>();
	AActor * a;

	while ((a=it.Next()))
	{
		a->DeleteAttachedLights();
	}
	// sleeping actors (STAT_DORMANT) are below STAT_FIRST_THINKING, so the loop above does not reach them
	auto dit = GetThinkerIterator<AActor>(NAME_None, STAT_DORMANT);
	while ((a = dit.Next()))
	{
		a->DeleteAttachedLights();
	}
}

//==========================================================================
//
//
//
//==========================================================================

void FLevelLocals::RecreateAllAttachedLights()
{
	auto it = GetThinkerIterator<AActor>();
	AActor * a;

	auto recreate = [](AActor *a)
	{
		if (!a->IsKindOf(NAME_DynamicLight))
		{
			a->SetDynamicLights();
		}
		else if (a->AttachedLights.Size() == 0)
		{
			::AttachLight(a);
			if (!(a->flags2 & MF2_DORMANT))
			{
				::ActivateLight(a);
			}
		}
	};
	while ((a=it.Next())) recreate(a);

	// Sleeping actors (STAT_DORMANT, e.g. far wall lights) are below STAT_FIRST_THINKING, so the loop above never reaches
	// them: after a save was loaded their lights were never created.
	auto dit = GetThinkerIterator<AActor>(NAME_None, STAT_DORMANT);
	while ((a = dit.Next())) recreate(a);
}

