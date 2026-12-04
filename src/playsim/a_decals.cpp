/*
** a_decals.cpp
**
** Implements the actor that represents decals in the level
**
**---------------------------------------------------------------------------
**
** Copyright 1998-2016 Marisa Heit
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** Code written prior to 2026 is also licensed under:
**
** SPDX-License-Identifier: BSD-3-Clause
**
**---------------------------------------------------------------------------
**
*/

#include "actor.h"
#include "a_sharedglobal.h"
#include "r_defs.h"
#include "p_local.h"
#include "p_trace.h"
#include "decallib.h"
#include "c_dispatch.h"
#include "d_net.h"
#include "doomstat.h"
#include "c_cvars.h"
#include "serializer_doom.h"
#include "doomdata.h"
#include "g_levellocals.h"
#include "vm.h"
#include "texturemanager.h"

EXTERN_CVAR (Bool, cl_spreaddecals)
EXTERN_CVAR (Int, cl_maxdecals)

CVAR(Bool, hc_wallchunk, true, CVAR_ARCHIVE)
CVAR(Int, hc_wallchunk_holes, 3, CVAR_ARCHIVE)
CVAR(Float, hc_wallchunk_radius, 20.f, CVAR_ARCHIVE)

int GetAverageColor(int index);

namespace
{
constexpr unsigned WallHoleCapacity = 32;

float LocalDecalSetting(const char *name, float fallback, float low, float high)
{
	const auto cvar = GetCVar(consoleplayer, name);
	if (!cvar) return fallback;
	return clamp(cvar->GetGenericRep(CVAR_Float).Float, low, high);
}

// Client-local history. Only the original decal counts as a hole.
struct WallHole
{
	DBaseDecal *Decal = nullptr;
	TArray<DBaseDecal *> Edges;
	F3DFloor *Floor = nullptr;

	void Remove()
	{
		for (auto &edge : Edges) RemoveDecal(edge);
		Edges.Clear();
		RemoveDecal(Decal);
	}

	static void RemoveDecal(DBaseDecal *&decal)
	{
		if (auto live = GC::ReadBarrier(decal))
		{
			live->Expired();
			live->Destroy();
			decal = nullptr;
		}
	}
};

WallHole WallHoles[WallHoleCapacity];
unsigned NextWallHole = 0;
WallHole *SpreadingWallHole = nullptr;

WallHole &RememberWallHole(DBaseDecal *decal, F3DFloor *floor)
{
	static const bool registered = [] {
		GC::AddMarkerFunc([] {
			for (auto &hole : WallHoles)
			{
				GC::Mark(hole.Decal);
				for (auto &edge : hole.Edges) GC::Mark(edge);
			}
		});
		return true;
	}();
	(void)registered;

	auto &hole = WallHoles[NextWallHole++ % WallHoleCapacity];
	hole.Decal = decal;
	hole.Edges.Clear();
	hole.Floor = floor;
	GC::WriteBarrier(decal);
	return hole;
}

bool IsBulletHoleTexture(const char *name)
{
	return !strnicmp(name, "HCHOLE", 6) || !strnicmp(name, "CHIP", 4);
}

}	// namespace (these two are shared with the renderer)

// Blast marks and wall chunks only go on wall parts taller than this (step risers and thin lintels drop them).
constexpr double MinBigMarkWall = 25;

// Current height of the wall part a decal sits on (floors can move: destructible floors, lifts).
double DecalWallPartHeight(const DBaseDecal *decal)
{
	side_t *wall = decal->Side;
	if (!wall) return 1e6;
	double x, y;
	decal->GetXY(wall, x, y);
	if ((decal->RenderFlags & RF_CLIPMASK) == RF_CLIPMID && decal->Sector)	// 3D floor side: the model sector's thickness
		return decal->Sector->ceilingplane.ZatPoint(x, y) - decal->Sector->floorplane.ZatPoint(x, y);
	line_t *line = wall->linedef;
	sector_t *front = line->sidedef[0] == wall ? line->frontsector : line->backsector;
	sector_t *back = line->sidedef[0] == wall ? line->backsector : line->frontsector;
	if (!back) return front->ceilingplane.ZatPoint(x, y) - front->floorplane.ZatPoint(x, y);
	switch (decal->RenderFlags & RF_RELMASK)
	{
	case RF_RELUPPER: return front->ceilingplane.ZatPoint(x, y) - back->ceilingplane.ZatPoint(x, y);
	case RF_RELLOWER: return back->floorplane.ZatPoint(x, y) - front->floorplane.ZatPoint(x, y);
	default: return min(front->ceilingplane.ZatPoint(x, y), back->ceilingplane.ZatPoint(x, y)) -
		max(front->floorplane.ZatPoint(x, y), back->floorplane.ZatPoint(x, y));
	}
}

bool BigMarkTooShort(const DBaseDecal *decal)
{
	if (!IsWallHoleOverlay(TexMan.GetGameTexture(decal->PicNum))) return false;
	// floors move slowly: recheck every 4 tics, staggered per decal so they don't all land on one frame
	const int tic = gametic + int((uintptr_t(decal) >> 4) & 3);
	if (decal->ShortCheckTic == INT_MIN || tic - decal->ShortCheckTic >= 4)
	{
		decal->ShortCheckTic = tic;
		decal->ShortCached = DecalWallPartHeight(decal) <= MinBigMarkWall;
	}
	return decal->ShortCached;
}

namespace
{
void ApplyImpactAppearance(DBaseDecal *decal, FTextureID surface)
{
	const auto pic = TexMan.GetGameTexture(decal->PicNum);
	if (!pic) return;
	const char *name = pic->GetName().GetChars();
	const bool hole = IsBulletHoleTexture(name);
	const bool blast = !strnicmp(name, "HCBLAST", 7);
	if (!hole && !blast && !IsWallHoleOverlay(pic)) return;
	const float scale = LocalDecalSetting(hole ? "hc_hole_scale" :
		blast ? "hc_blastdecal_scale" : "hc_wallchunk_scale", blast ? 2.f : 1.f, 0.1f, 8.f);
	decal->ScaleX *= scale;
	decal->ScaleY *= scale;
	// Random look per mark (client RNG only): separate x/y scale, mirroring, small position shift.
	static FCRandom pr_hcjitter("HCDecalJitter");
	if (!hole)
	{
		const double sj = blast ? LocalDecalSetting("hc_blastdecal_jitter_scale", 0.2f, 0.f, 0.9f)
			: LocalDecalSetting("hc_decal_jitter_scale", 0.4f, 0.f, 0.9f);
		decal->ScaleX *= 1. + pr_hcjitter.RandomFloat(-sj, sj);
		decal->ScaleY *= 1. + pr_hcjitter.RandomFloat(-sj, sj);
	}
	if (LocalDecalSetting("hc_decal_randomflip", 1.f, 0.f, 1.f) > 0.f)
		decal->RenderFlags ^= pr_hcjitter() & (RF_XFLIP | RF_YFLIP);
	const double pj = LocalDecalSetting("hc_decal_jitter_pos", 1.5f, 0.f, 16.f);
	if (pj > 0. && decal->Side && decal->Side->linedef)
	{
		const double len = decal->Side->linedef->Delta().Length();
		if (len > 0.) decal->LeftDistance = clamp(decal->LeftDistance + pr_hcjitter.RandomFloat(-pj, pj) / len, 0., 1.);
		decal->Z += pr_hcjitter.RandomFloat(-pj, pj);
	}
	const float tint = LocalDecalSetting("hc_decal_tint", 0.2f, 0.f, 1.f);
	if (tint <= 0.f || (hole && strnicmp(name, "CHIP", 4))) return;
	const PalEntry color = GetAverageColor(surface.GetIndex());
	if (!strnicmp(name, "CHIP", 4))
		decal->SetShade(uint8_t(color.r * tint), uint8_t(color.g * tint), uint8_t(color.b * tint));
	else if (!hole)
		decal->AlphaColor = color;
}

}


//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------


struct SpreadInfo
{
	double DecalWidth, DecalLeft, DecalRight;
	double SpreadZ;
	const DBaseDecal *SpreadSource;
	const FDecalTemplate *SpreadTemplate;
	TArray<side_t *> SpreadStack;
};


//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

IMPLEMENT_CLASS(DBaseDecal, false, true)

IMPLEMENT_POINTERS_START(DBaseDecal)
	IMPLEMENT_POINTER(WallPrev)
	IMPLEMENT_POINTER(WallNext)
IMPLEMENT_POINTERS_END

IMPLEMENT_CLASS(DImpactDecal, false, false)

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DBaseDecal::Construct(double z)
{
	Z = z;
	RenderStyle = STYLE_None;
	PicNum.SetInvalid();
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DBaseDecal::Construct(const AActor *basis)
{
	Z = basis->Z();
	ScaleX = basis->Scale.X;
	ScaleY = basis->Scale.Y;
	Alpha = basis->Alpha;
	AlphaColor = basis->fillcolor;
	Translation = basis->Translation;
	PicNum = basis->picnum;
	RenderFlags = basis->renderflags;
	RenderStyle = basis->RenderStyle;
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DBaseDecal::Construct(const DBaseDecal *basis)
{
	LeftDistance = basis->LeftDistance;
	Z = basis->Z;
	ScaleX = basis->ScaleX;
	ScaleY = basis->ScaleY;
	Alpha = basis->Alpha;
	AlphaColor = basis->AlphaColor;
	Translation = basis->Translation;
	PicNum = basis->PicNum;
	RenderFlags = basis->RenderFlags;
	RenderStyle = basis->RenderStyle;

}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DBaseDecal::OnDestroy ()
{
	Remove ();
	Super::OnDestroy();
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DBaseDecal::Remove ()
{
	if (WallPrev == nullptr)
	{
		if (Side != nullptr) Side->AttachedDecals = WallNext;
	}
	else WallPrev->WallNext = WallNext;

	if (WallNext != nullptr) WallNext->WallPrev = WallPrev;

	WallPrev = nullptr;
	WallNext = nullptr;
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DBaseDecal::Serialize(FSerializer &arc)
{
	Super::Serialize (arc);
	if (arc.isWriting())
	{
		// Permanent decals may have transient impact decals between their saved links.
		auto prev = WallPrev;
		auto next = WallNext;
		while (prev && prev->IsClientSide()) prev = prev->WallPrev;
		while (next && next->IsClientSide()) next = next->WallNext;
		arc("wallprev", prev)("wallnext", next);
	}
	else
	{
		arc("wallprev", WallPrev)("wallnext", WallNext);
	}
	arc("leftdistance", LeftDistance)
		("z", Z)
		("scalex", ScaleX)
		("scaley", ScaleY)
		("alpha", Alpha)
		("alphacolor", AlphaColor)
		("translation", Translation)
		("picnum", PicNum)
		("renderflags", RenderFlags)
		("renderstyle", RenderStyle)
		("side", Side)
		("sector", Sector);
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DBaseDecal::GetXY (side_t *wall, double &ox, double &oy) const
{
	line_t *line = wall->linedef;
	vertex_t *v1, *v2;

	if (line->sidedef[0] == wall)
	{
		v1 = line->v1;
		v2 = line->v2;
	}
	else
	{
		v1 = line->v2;
		v2 = line->v1;
	}

	double dx = v2->fX() - v1->fX();
	double dy = v2->fY() - v1->fY();

	ox = v1->fX() + LeftDistance * dx;
	oy = v1->fY() + LeftDistance * dy;
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DBaseDecal::SetShade (uint32_t rgb)
{
	PalEntry *entry = (PalEntry *)&rgb;
	AlphaColor = rgb | (ColorMatcher.Pick (entry->r, entry->g, entry->b) << 24);
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DBaseDecal::SetShade (int r, int g, int b)
{
	AlphaColor = MAKEARGB(ColorMatcher.Pick (r, g, b), r, g, b);
}

//----------------------------------------------------------------------------
//
// Returns the texture the decal stuck to.
//
//----------------------------------------------------------------------------

FTextureID DBaseDecal::StickToWall (side_t *wall, double x, double y, F3DFloor *ffloor)
{
	Side = wall;
	WallPrev = wall->AttachedDecals;

	while (WallPrev != nullptr && WallPrev->WallNext != nullptr)
	{
		WallPrev = WallPrev->WallNext;
	}
	if (WallPrev != nullptr) WallPrev->WallNext = this;
	else wall->AttachedDecals = this;
	WallNext = nullptr;


	sector_t *front, *back;
	line_t *line;
	FTextureID tex;

	line = wall->linedef;
	if (line->sidedef[0] == wall)
	{
		front = line->frontsector;
		back = line->backsector;
	}
	else
	{
		front = line->backsector;
		back = line->frontsector;
	}
	if (back == NULL)
	{
		RenderFlags |= RF_RELMID;
		if (line->flags & ML_DONTPEGBOTTOM)
			Z -= front->GetPlaneTexZ(sector_t::floor);
		else
			Z -= front->GetPlaneTexZ(sector_t::ceiling);
		tex = wall->GetTexture(side_t::mid);
	}
	else if (back->floorplane.ZatPoint (x, y) >= Z)
	{
		RenderFlags |= RF_RELLOWER|RF_CLIPLOWER;
		if (line->flags & ML_DONTPEGBOTTOM)
			Z -= front->GetPlaneTexZ(sector_t::ceiling);
		else
			Z -= back->GetPlaneTexZ(sector_t::floor);
		tex = wall->GetTexture(side_t::bottom);
	}
	else if (back->ceilingplane.ZatPoint (x, y) <= Z)
	{
		RenderFlags |= RF_RELUPPER|RF_CLIPUPPER;
		if (line->flags & ML_DONTPEGTOP)
			Z -= front->GetPlaneTexZ(sector_t::ceiling);
		else
			Z -= back->GetPlaneTexZ(sector_t::ceiling);
		tex = wall->GetTexture(side_t::top);
	}
	else if (ffloor) // this is a 3d-floor segment - do this only if we know which one!
	{
		Sector=ffloor->model;
		RenderFlags |= RF_RELMID|RF_CLIPMID;
		if (line->flags & ML_DONTPEGBOTTOM)
			Z -= Sector->GetPlaneTexZ(sector_t::floor);
		else
			Z -= Sector->GetPlaneTexZ(sector_t::ceiling);

		if (ffloor->flags & FF_UPPERTEXTURE)
		{
			tex = wall->GetTexture(side_t::top);
		}
		else if (ffloor->flags & FF_LOWERTEXTURE)
		{
			tex = wall->GetTexture(side_t::bottom);
		}
		else
		{
			tex = ffloor->master->sidedef[0]->GetTexture(side_t::mid);
		}
	}
	else return FNullTextureID();
	CalcFracPos (wall, x, y);

	auto texture = TexMan.GetGameTexture(tex);

	if (texture == NULL || texture->allowNoDecals())
	{
		return FNullTextureID();
	}

	return tex;
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

double DBaseDecal::GetRealZ (const side_t *wall) const
{
	const line_t *line = wall->linedef;
	const sector_t *front, *back;

	if (line->sidedef[0] == wall)
	{
		front = line->frontsector;
		back = line->backsector;
	}
	else
	{
		front = line->backsector;
		back = line->frontsector;
	}
	if (back == NULL)
	{
		back = front;
	}

	switch (RenderFlags & RF_RELMASK)
	{
	default:
		return Z;
	case RF_RELUPPER:
		if (line->flags & ML_DONTPEGTOP)
		{
			return Z + front->GetPlaneTexZ(sector_t::ceiling);
		}
		else
		{
			return Z + back->GetPlaneTexZ(sector_t::ceiling);
		}
	case RF_RELLOWER:
		if (line->flags & ML_DONTPEGBOTTOM)
		{
			return Z + front->GetPlaneTexZ(sector_t::ceiling);
		}
		else
		{
			return Z + back->GetPlaneTexZ(sector_t::floor);
		}
	case RF_RELMID:
		if (line->flags & ML_DONTPEGBOTTOM)
		{
			return Z + front->GetPlaneTexZ(sector_t::floor);
		}
		else
		{
			return Z + front->GetPlaneTexZ(sector_t::ceiling);
		}
	}
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DBaseDecal::CalcFracPos (side_t *wall, double x, double y)
{
	line_t *line = wall->linedef;
	vertex_t *v1, *v2;

	if (line->sidedef[0] == wall)
	{
		v1 = line->v1;
		v2 = line->v2;
	}
	else
	{
		v1 = line->v2;
		v2 = line->v1;
	}

	double dx = v2->fX() - v1->fX();
	double dy = v2->fY() - v1->fY();

	if (fabs(dx) > fabs(dy))
	{
		LeftDistance = (x - v1->fX()) / dx;
	}
	else if (dy != 0)
	{
		LeftDistance = (y - v1->fY()) / dy;
	}
	else
	{
		LeftDistance = 0;
	}
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

static void GetWallStuff (side_t *wall, vertex_t *&v1, double &ldx, double &ldy)
{
	line_t *line = wall->linedef;
	if (line->sidedef[0] == wall)
	{
		v1 = line->v1;
		ldx = line->Delta().X;
		ldy = line->Delta().Y;
	}
	else
	{
		v1 = line->v2;
		ldx = -line->Delta().X;
		ldy = -line->Delta().Y;
	}
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

static double Length (double dx, double dy)
{
	return DVector2(dx, dy).Length();
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

static side_t *NextWall (const side_t *wall)
{
	line_t *line = wall->linedef;

	if (line->sidedef[0] == wall)
	{
		if (line->sidedef[1] != NULL)
		{
			return line->sidedef[1];
		}
	}
	else if (line->sidedef[1] == wall)
	{
		return line->sidedef[0];
	}
	return NULL;
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DBaseDecal::SpreadLeft (double r, vertex_t *v1, side_t *feelwall, F3DFloor *ffloor, SpreadInfo *spread)
{
	double ldx, ldy;

	spread->SpreadStack.Push (feelwall);

	while (r < 0 && feelwall->LeftSide != NO_SIDE)
	{
		double startr = r;

		double x = v1->fX();
		double y = v1->fY();

		feelwall = &feelwall->GetLevel()->sides[feelwall->LeftSide];
		GetWallStuff (feelwall, v1, ldx, ldy);
		double wallsize = Length (ldx, ldy);
		r += spread->DecalLeft;
		x += r*ldx / wallsize;
		y += r*ldy / wallsize;
		r = wallsize + startr;
		spread->SpreadSource->CloneSelf (spread->SpreadTemplate, x, y, spread->SpreadZ, feelwall, ffloor);
		spread->SpreadStack.Push (feelwall);

		side_t *nextwall = NextWall (feelwall);
		if (nextwall != NULL && nextwall->LeftSide != NO_SIDE)
		{
			int i;

			for (i = spread->SpreadStack.Size(); i-- > 0; )
			{
				if (spread->SpreadStack[i] == nextwall)
					break;
			}
			if (i == -1)
			{
				vertex_t *v2;

				GetWallStuff (nextwall, v2, ldx, ldy);
				SpreadLeft (startr, v2, nextwall, ffloor, spread);
			}
		}
	}
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DBaseDecal::SpreadRight (double r, side_t *feelwall, double wallsize, F3DFloor *ffloor, SpreadInfo *spread)
{
	vertex_t *v1;
	double x, y, ldx, ldy;

	spread->SpreadStack.Push (feelwall);

	while (r > wallsize && feelwall->RightSide != NO_SIDE)
	{
		feelwall = &feelwall->GetLevel()->sides[feelwall->RightSide];

		side_t *nextwall = NextWall (feelwall);
		if (nextwall != NULL && nextwall->LeftSide != NO_SIDE)
		{
			int i;

			for (i = spread->SpreadStack.Size(); i-- > 0; )
			{
				if (spread->SpreadStack[i] == nextwall)
					break;
			}
			if (i == -1)
			{
				SpreadRight (r, nextwall, wallsize, ffloor, spread);
			}
		}

		r = spread->DecalWidth - r + wallsize - spread->DecalLeft;
		GetWallStuff (feelwall, v1, ldx, ldy);
		x = v1->fX();
		y = v1->fY();
		wallsize = Length (ldx, ldy);
		x -= r*ldx / wallsize;
		y -= r*ldy / wallsize;
		r = spread->DecalRight - r;
		spread->SpreadSource->CloneSelf (spread->SpreadTemplate, x, y, spread->SpreadZ, feelwall, ffloor);
		spread->SpreadStack.Push (feelwall);
	}
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DBaseDecal::Spread (const FDecalTemplate *tpl, side_t *wall, double x, double y, double z, F3DFloor * ffloor)
{
	SpreadInfo spread;
	FGameTexture *tex;
	vertex_t *v1;
	double rorg, ldx, ldy;

	GetWallStuff (wall, v1, ldx, ldy);
	rorg = Length (x - v1->fX(), y - v1->fY());

	if ((tex = TexMan.GetGameTexture(PicNum)) == NULL)
	{
		return;
	}

	double dwidth = tex->GetDisplayWidth ();

	spread.DecalWidth = dwidth * ScaleX;
	spread.DecalLeft = tex->GetDisplayLeftOffset() * ScaleX;
	spread.DecalRight = spread.DecalWidth - spread.DecalLeft;
	spread.SpreadSource = this;
	spread.SpreadTemplate = tpl;
	spread.SpreadZ = z;

	// Try spreading left first
	SpreadLeft (rorg - spread.DecalLeft, v1, wall, ffloor, &spread);
	spread.SpreadStack.Clear ();

	// Then try spreading right
	SpreadRight (rorg + spread.DecalRight, wall,
			Length (wall->linedef->Delta().X, wall->linedef->Delta().Y), ffloor, &spread);
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

DBaseDecal *DBaseDecal::CloneSelf (const FDecalTemplate *tpl, double ix, double iy, double iz, side_t *wall, F3DFloor * ffloor) const
{
	DBaseDecal *decal = Level->CreateThinker<DBaseDecal>(iz);
	if (decal != NULL)
	{
		if (decal->StickToWall (wall, ix, iy, ffloor).isValid())
		{
			tpl->ApplyToDecal (decal, wall);
			decal->AlphaColor = AlphaColor;
			decal->RenderFlags = (decal->RenderFlags & RF_DECALMASK) |
								 (this->RenderFlags & ~RF_DECALMASK);
		}
		else
		{
			decal->Destroy();
			return NULL;
		}
	}
	return decal;
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DImpactDecal::CheckMax ()
{
	if (++Level->ImpactDecalCount >= cl_maxdecals)
	{
		// Legacy saves can still contain impact decals in the regular pool.
		DThinker *thinker = Level->FirstThinker(STAT_AUTODECAL);
		if (thinker == nullptr) thinker = Level->FirstClientSideThinker(STAT_AUTODECAL);
		if (thinker != NULL)
		{
			thinker->Destroy();
			Level->ImpactDecalCount--;
		}
	}
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void DImpactDecal::Expired()
{
	Level->ImpactDecalCount--;
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

DBaseDecal* DImpactDecal::StaticCreate (FLevelLocals *Level, const char *name, const DVector3 &pos, side_t *wall, F3DFloor * ffloor, PalEntry color, FTranslationID translation)
{
	if (cl_maxdecals > 0)
	{
		const FDecalTemplate *tpl = DecalLibrary.GetDecalByName (name);

		if (tpl != NULL && (tpl = tpl->GetDecal()) != NULL)
		{
			return StaticCreate (Level, tpl, pos, wall, ffloor, color, translation);
		}
	}
	return nullptr;
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

DBaseDecal* DImpactDecal::StaticCreate (FLevelLocals *Level, const FDecalTemplate *tpl, const DVector3 &pos, side_t *wall, F3DFloor * ffloor, PalEntry color, FTranslationID translation, bool permanent)
{
	DBaseDecal *decal = NULL;
	if (tpl != NULL && ((cl_maxdecals > 0 && !(wall->Flags & WALLF_NOAUTODECALS)) || permanent))
	{
		if (tpl->LowerDecal)
		{
			int lowercolor;
			const FDecalTemplate * tpl_low = tpl->LowerDecal->GetDecal();

			// If the default color of the lower decal is the same as the main decal's
			// apply the custom color as well.
			if (tpl->ShadeColor != tpl_low->ShadeColor) lowercolor=0;
			else lowercolor = color;

			StaticCreate (Level, tpl_low, pos, wall, ffloor, lowercolor, translation, permanent);
		}
		if (!permanent) decal = Level->CreateClientSideThinker<DImpactDecal>(pos.Z);
		else decal = Level->CreateThinker<DBaseDecal>(pos.Z);
		if (decal == NULL)
		{
			return NULL;
		}

		const auto surfaceTexture = decal->StickToWall(wall, pos.X, pos.Y, ffloor);
		if (!surfaceTexture.isValid())
		{
			decal->Destroy();
			return NULL;
		}

		tpl->ApplyToDecal (decal, wall);
		if (color != 0)
		{
			decal->SetShade (color.r, color.g, color.b);
		}

		// [Nash] Translatable opaque decal. Note that the decal must be unshaded for this to work.
		if (translation != NO_TRANSLATION && tpl->ShadeColor == 0 && tpl->translatable)
		{
			decal->SetTranslation(translation);
			decal->RenderStyle = STYLE_Normal;
		}

		if (!permanent) ApplyImpactAppearance(decal, surfaceTexture);
		if (!permanent && BigMarkTooShort(decal))
		{
			decal->Destroy();
			return nullptr;
		}
		const auto cap = FindCVar("hc_hole_overlap", nullptr);
		const int overlapLimit = cap ? clamp(cap->GetGenericRep(CVAR_Int).Int, 1, 16) : 3;
		const bool bulletHole = !permanent && decal->PicNum.isValid() && IsBulletHoleTexture(TexMan.GetGameTexture(decal->PicNum)->GetName().GetChars());
		int overlapping = 0;
		DBaseDecal *stack[16];
		DVector3 stackCenter = pos;
		if (bulletHole)
		{
			const auto surface = decal->RenderFlags & (RF_RELMASK | RF_CLIPMASK);
			for (auto other = wall->AttachedDecals; other; other = other->WallNext)
			{
				if (other == decal || other->Sector != decal->Sector ||
					(other->RenderFlags & (RF_RELMASK | RF_CLIPMASK)) != surface) continue;
				auto texture = TexMan.GetGameTexture(other->PicNum);
				if (!texture) continue;
				const char *name = texture->GetName().GetChars();
				const bool overlay = IsWallHoleOverlay(texture);
				if (!overlay && !IsBulletHoleTexture(name)) continue;
				DVector3 at(0, 0, other->GetRealZ(wall));
				other->GetXY(wall, at.X, at.Y);
				const double radius = overlay ? 0.32 * texture->GetDisplayWidth() * other->ScaleX : 2.5;
				if ((at - pos).LengthSquared() > radius * radius) continue;
				if (overlay)
				{
					decal->Destroy();
					return nullptr;
				}
				if (overlapping < overlapLimit)
				{
					stack[overlapping++] = other;
					stackCenter += at;
				}
			}
		}

		WallHole *hole = nullptr;
		if (bulletHole && hc_wallchunk)
		{
			hole = &RememberWallHole(decal, ffloor);
			WallHole *nearby[WallHoleCapacity] = {hole};
			int count = 1;
			DVector3 center = pos;
			const double radius = clamp<double>(hc_wallchunk_radius, 1, 128);
			const auto surface = decal->RenderFlags & (RF_RELMASK | RF_CLIPMASK);
			// Visible holes stay eligible regardless of shot cadence. Scan the bounded history on impact.
			for (unsigned i = 2; i <= WallHoleCapacity; ++i)
			{
				auto &recent = WallHoles[(NextWallHole - i) % WallHoleCapacity];
				auto other = GC::ReadBarrier(recent.Decal);
				if (!other || other->Level != Level || other->Side != wall || recent.Floor != ffloor ||
					other->Sector != decal->Sector || (other->RenderFlags & (RF_RELMASK | RF_CLIPMASK)) != surface)
					continue;

				DVector3 at(0, 0, other->GetRealZ(wall));
				other->GetXY(wall, at.X, at.Y);
				if ((at - pos).LengthSquared() > radius * radius) continue;
				nearby[count++] = &recent;
				center += at;
			}

			const bool capped = overlapping >= overlapLimit;
			if (capped || count >= clamp<int>(hc_wallchunk_holes, 2, WallHoleCapacity))
			{
				center = capped ? stackCenter / (overlapping + 1) : center / count;
				// The decal library selects a WallChunk variant with its client RNG.
				if (const auto chunkTemplate = DecalLibrary.GetDecalByName("WallChunk"))
				{
					auto chunk = Level->CreateClientSideThinker<DImpactDecal>(center.Z);
					const auto chunkSurface = chunk->StickToWall(wall, center.X, center.Y, ffloor);
					if (chunkSurface.isValid() &&
						chunk->Sector == decal->Sector && (chunk->RenderFlags & (RF_RELMASK | RF_CLIPMASK)) == surface &&
						DecalWallPartHeight(chunk) > MinBigMarkWall)
					{
						if (capped)
						{
							for (int i = 0; i < overlapping; ++i)
							{
								bool tracked = false;
								for (auto &recent : WallHoles)
								{
									if (GC::ReadBarrier(recent.Decal) != stack[i]) continue;
									recent.Remove();
									tracked = true;
									break;
								}
								if (!tracked) WallHole::RemoveDecal(stack[i]);
							}
						}
						else for (int i = 1; i < count; ++i) nearby[i]->Remove();
						hole->Decal = nullptr;
						decal->Destroy();
						chunk->CheckMax();
						chunkTemplate->ApplyToDecal(chunk, wall);
						ApplyImpactAppearance(chunk, chunkSurface);
						return chunk;
					}
					chunk->Destroy();
				}
			}
		}

		// The incoming hit can still promote a cluster before the overlap limit applies.
		if (overlapping >= overlapLimit)
		{
			if (hole) hole->Decal = nullptr;
			decal->Destroy();
			return nullptr;
		}

		if (!permanent) static_cast<DImpactDecal*>(decal)->CheckMax();
		if (cl_spreaddecals && decal->PicNum.isValid())
		{
			SpreadingWallHole = hole;
			decal->Spread(tpl, wall, pos.X, pos.Y, pos.Z, ffloor);
			SpreadingWallHole = nullptr;
		}
	}
	return decal;
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

DBaseDecal *DImpactDecal::CloneSelf (const FDecalTemplate *tpl, double ix, double iy, double iz, side_t *wall, F3DFloor * ffloor) const
{
	if (wall->Flags & WALLF_NOAUTODECALS)
	{
		return NULL;
	}

	DImpactDecal *decal = Level->CreateClientSideThinker<DImpactDecal>(iz);
	if (decal != NULL)
	{
		const auto surfaceTexture = decal->StickToWall(wall, ix, iy, ffloor);
		if (surfaceTexture.isValid())
		{
			decal->CheckMax();
			tpl->ApplyToDecal (decal, wall);
			decal->AlphaColor = AlphaColor;
			ApplyImpactAppearance(decal, surfaceTexture);
			if (BigMarkTooShort(decal))	// spread piece landing on a short wall part
			{
				decal->Destroy();
				return NULL;
			}

			// [Nash] Translatable opaque decal
			if (tpl->ShadeColor == 0 && tpl->translatable)
			{
				decal->SetTranslation(Translation);
				decal->RenderStyle = STYLE_Normal;
			}

			decal->RenderFlags = (decal->RenderFlags & RF_DECALMASK) |
								 (this->RenderFlags & ~RF_DECALMASK);
			if (SpreadingWallHole)
			{
				SpreadingWallHole->Edges.Push(decal);
				GC::WriteBarrier(decal);
			}
		}
		else
		{
			decal->Destroy();
			return NULL;
		}
	}
	return decal;
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

void SprayDecal(AActor *shooter, const char *name, double distance, DVector3 offset, DVector3 direction, bool useBloodColor, uint32_t decalColor, FTranslationID translation)
{
	//just in case
	if (!shooter)
		return;

	FTraceResults trace;
	DVector3 off(0, 0, 0), dir(0, 0, 0);

	//use vanilla offset only if "custom" equal to zero
	if (offset.isZero() )
		off = shooter->PosPlusZ(shooter->Height / 2);

	else
		off = shooter->Pos() + offset;

	//same for direction
	if (direction.isZero() )
	{
		DAngle ang = shooter->Angles.Yaw;
		DAngle pitch = shooter->Angles.Pitch;
		double c = pitch.Cos();
		dir = DVector3(c * ang.Cos(), c * ang.Sin(), -pitch.Sin());
	}

	else
		dir = direction;

	auto trans = useBloodColor ? shooter->BloodTranslation : translation;
	PalEntry entry = !useBloodColor ? (PalEntry)decalColor : shooter->BloodColor;

	if (Trace(off, shooter->Sector, dir, distance, 0, ML_BLOCKEVERYTHING, shooter, trace, TRACE_NoSky))
	{
		if (trace.HitType == TRACE_HitWall)
		{
			DImpactDecal::StaticCreate(shooter->Level, name, trace.HitPos, trace.Line->sidedef[trace.Side], trace.ffloor, entry, trans);
		}
	}
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

DBaseDecal *ShootDecal(FLevelLocals *Level, const FDecalTemplate *tpl, sector_t *sec, double x, double y, double z, DAngle angle, double tracedist, bool permanent)
{
	if (tpl == NULL || (tpl = tpl->GetDecal()) == NULL)
	{
		return NULL;
	}

	FTraceResults trace;

	Trace(DVector3(x,y,z), sec, DVector3(angle.ToVector(), 0), tracedist, 0, 0, NULL, trace, TRACE_NoSky);

	if (trace.HitType == TRACE_HitWall)
	{
		return DImpactDecal::StaticCreate(Level, tpl, trace.HitPos, trace.Line->sidedef[trace.Side], trace.ffloor, 0, NO_TRANSLATION, permanent);
	}
	return NULL;
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

static void SpawnDecal(AActor *self)
{
	const FDecalTemplate *tpl = nullptr;

	if (self->args[0] < 0)
	{
		FName name = ENamedName(-self->args[0]);
		tpl = DecalLibrary.GetDecalByName(name.GetChars());
	}
	else
	{
		int decalid = self->args[0] + (self->args[1] << 8); // [KS] High byte for decals.
		tpl = DecalLibrary.GetDecalByNum(decalid);
	}

	// If no decal is specified, don't try to create one.
	if (tpl != nullptr)
	{
		if (!tpl->PicNum.Exists())
		{
			Printf("Decal actor at (%f,%f) does not have a valid texture\n", self->X(), self->Y());
		}
		else
		{
			// Look for a wall within 64 units behind the actor. If none can be
			// found, then no decal is created, and this actor is destroyed
			// without effectively doing anything.
			if (!ShootDecal(self->Level, tpl, self->Sector, self->X(), self->Y(), self->Z(), self->Angles.Yaw + DAngle::fromDeg(180), 64., true))
			{
				DPrintf (DMSG_WARNING, "Could not find a wall to stick decal to at (%f,%f)\n", self->X(), self->Y());
			}
		}
	}
	else
	{
		DPrintf (DMSG_ERROR, "Decal actor at (%f,%f) does not have a good template\n", self->X(), self->Y());
	}
}

DEFINE_ACTION_FUNCTION_NATIVE(ADecal, SpawnDecal, SpawnDecal)
{
	PARAM_SELF_PROLOGUE(AActor);
	SpawnDecal(self);
	return 0;
}

//----------------------------------------------------------------------------
//
//
//
//----------------------------------------------------------------------------

static int GetDecalName(AActor* self)
{
	return self->DecalGenerator != nullptr ? self->DecalGenerator->GetDecalName().GetIndex() : NAME_None;
}

DEFINE_ACTION_FUNCTION_NATIVE(AActor, GetDecalName, GetDecalName)
{
	PARAM_SELF_PROLOGUE(AActor);
	ACTION_RETURN_INT(GetDecalName(self));
}

//----------------------------------------------------------------------------
//
// HEADoom fake lights (fakelights.zc): a soft glow on a wall near a light.
// Clientside and exempt from cl_maxdecals, fullbright,
// additive and tinted, scaled per light. Not spread: the script sprays every wall in
// reach, each centered where the light is nearest that wall's plane (pos, may lie past
// the line's ends or the part's edges), so pieces on neighbouring walls and parts line up.
// Sticks to the wall part (lower/middle/upper) that holds height partz; the renderer clips it to that part.
//
//----------------------------------------------------------------------------

DEFINE_ACTION_FUNCTION(AActor, SprayLightDecal)
{
	PARAM_PROLOGUE;
	PARAM_NAME(name);
	PARAM_FLOAT(x);
	PARAM_FLOAT(y);
	PARAM_FLOAT(z);
	PARAM_FLOAT(partz);
	PARAM_POINTER(ln, line_t);
	PARAM_INT(side);
	PARAM_COLOR(col);
	PARAM_FLOAT(alpha);
	PARAM_FLOAT(scale);
	PARAM_POINTER(out, TArray<DObject *>);
	const FDecalTemplate *tpl = DecalLibrary.GetDecalByName(name.GetChars());
	if (tpl) tpl = tpl->GetDecal();
	if (!tpl || !ln || !out || side < 0 || side > 1 || !ln->sidedef[side]) ACTION_RETURN_INT(0);
	side_t *wall = ln->sidedef[side];
	DBaseDecal *decal = currentVMLevel->CreateClientSideThinker<DBaseDecal>(partz);
	if (!decal->StickToWall(wall, x, y, nullptr).isValid())
	{
		decal->Destroy();
		ACTION_RETURN_INT(0);
	}
	decal->Z += z - partz;	// StickToWall stored partz relative to the part; move the center to z
	tpl->ApplyToDecal(decal, wall);
	decal->SetShade(col.r, col.g, col.b);
	decal->RenderStyle = STYLE_Add;	// tinted by the shade in hw_decal.cpp
	decal->HazeGlow = alpha < 0;	// negative alpha: a haze, added (hw_decal.cpp)
	decal->RenderFlags |= RF_FULLBRIGHT;
	decal->Alpha = fabs(alpha);
	decal->ScaleX *= scale;
	decal->ScaleY *= scale;
	out->Push(decal);
	ACTION_RETURN_INT(1);
}

// BaseDecal has no script type, so script cannot call Destroy() on it (crashes in the scope check)
DEFINE_ACTION_FUNCTION(AActor, DestroyLightDecal)
{
	PARAM_PROLOGUE;
	PARAM_OBJECT(o, DObject);
	auto d = dyn_cast<DBaseDecal>(o);
	if (d && !(d->ObjectFlags & OF_EuthanizeMe)) d->Destroy();
	return 0;
}

DEFINE_ACTION_FUNCTION(AActor, ClearLightDecals)
{
	PARAM_PROLOGUE;
	PARAM_NAME(name);
	const FDecalTemplate *tpl = DecalLibrary.GetDecalByName(name.GetChars());
	if (tpl) tpl = tpl->GetDecal();
	if (!tpl) return 0;
	TArray<DBaseDecal *> kill;
	for (bool clientside : {false, true})
	{
		TThinkerIterator<DBaseDecal> it(currentVMLevel, STAT_DECAL, clientside);
		for (DBaseDecal *d; (d = it.Next()) != nullptr; )
		{
			if (d->PicNum == tpl->PicNum && (d->RenderFlags & RF_FULLBRIGHT)) kill.Push(d);
		}
	}
	for (auto d : kill) d->Destroy();
	return 0;
}

// HEADoom debug: list fake-light wall glows (SprayLightDecal) within 400 units of the player
CCMD(lightglows)
{
	auto mo = players[consoleplayer].mo;
	if (!mo) return;
	auto it = primaryLevel->GetClientSideThinkerIterator<DBaseDecal>(NAME_None, STAT_DECAL);
	int n = 0;
	for (DBaseDecal *d; (d = it.Next()) != nullptr; )
	{
		if (!(d->RenderFlags & RF_FULLBRIGHT) || d->AlphaColor == 0 || !d->Side) continue;
		double x, y;
		d->GetXY(d->Side, x, y);
		if ((DVector2(x, y) - mo->Pos().XY()).Length() > 400) continue;
		n++;
		Printf("glow line %d side %d tier %d at %.0f %.0f %.0f alpha %.2f scale %.2f\n", d->Side->linedef->Index(), d->Side == d->Side->linedef->sidedef[0] ? 0 : 1, int(d->RenderFlags & RF_RELMASK), x, y, d->GetRealZ(d->Side), d->Alpha, d->ScaleX);
	}
	Printf("%d glows\n", n);
}

// HEADoom debug: list fake-light floor/ceiling glows (HC_FakeLight) within 600 units of the player
CCMD(fakeglows)
{
	auto mo = players[consoleplayer].mo;
	if (!mo) return;
	auto cls = PClass::FindActor("HC_FakeLight");
	if (!cls) return;
	TThinkerIterator<AActor> it(primaryLevel, cls, MAX_STATNUM + 1, true);
	int n = 0;
	for (AActor *a; (a = it.Next()) != nullptr; )
	{
		if ((a->Pos().XY() - mo->Pos().XY()).Length() > 600) continue;
		n++;
		Printf("fakeglow at %.0f %.0f z %.2f sector %d floor %.2f ceil %.2f radius %.0f alpha %.2f\n", a->X(), a->Y(), a->Z(), a->Sector->Index(),
			a->Sector->floorplane.ZatPoint(a), a->Sector->ceilingplane.ZatPoint(a), a->Scale.X * 32, a->Alpha);
	}
	Printf("%d fake glows\n", n);
}
