/*
** hw_decal.cpp
**
** OpenGL decal processing code
**
**---------------------------------------------------------------------------
**
** Copyright 2003-2018 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#include <algorithm>
#include <tuple>
#include "doomdata.h"
#include "a_sharedglobal.h"
#include "r_utility.h"
#include "g_levellocals.h"
#include "hw_material.h"
#include "hw_cvars.h"
#include "hwrenderer/scene/hw_drawstructs.h"
#include "hwrenderer/scene/hw_drawinfo.h"
#include "hw_lighting.h"
#include "hw_clock.h"
#include "flatvertices.h"
#include "hw_renderstate.h"
#include "texturemanager.h"
#include "decallib.h"
#include "c_cvars.h"

// HEADoom: draw runs of fake-light wall glows as one draw call (HC_FlushGlowBatch). Off = one draw per glow, as before.
CVAR(Bool, gl_glowbatch, true, 0)

//==========================================================================
//
//
//
//==========================================================================

static float HC_DecalDepthStrength(bool blast)
{
	const auto enabled = FindCVar("hc_decaldepth", nullptr);
	if (!enabled || !enabled->GetGenericRep(CVAR_Bool).Bool) return 0.f;
	const auto strength = FindCVar(blast ? "hc_blastdepth_strength" : "hc_decaldepth_strength", nullptr);
	return strength ? clamp(strength->GetGenericRep(CVAR_Float).Float, 0.1f, blast ? 8.f : 6.f) : (blast ? 3.f : 1.f);
}

void HC_BindDecalMaterial(FRenderState &state, FGameTexture *texture, int clampMode,
	FTranslationID translation, int overrideShader, PalEntry surfaceColor)
{
	const int shader = texture->GetShaderIndex();
	const bool depthMaterial = shader >= FIRST_USER_SHADER &&
		usershaders[shader - FIRST_USER_SHADER].shader.CompareNoCase("shaders/decaldepth.fp") == 0;
	const bool blast = depthMaterial && !strnicmp(texture->GetName().GetChars(), "HCBLAST", 7);
	const float depth = depthMaterial ? HC_DecalDepthStrength(blast) : 0.f;
	float tint = 0.f;
	if (depthMaterial && surfaceColor.a)
	{
		const auto value = FindCVar("hc_decal_tint", nullptr);
		tint = value ? clamp(value->GetGenericRep(CVAR_Float).Float, 0.f, 1.f) : 0.2f;
	}
	float distance = 0.f;
	if (depth > 0.f)
	{
		const auto value = FindCVar("hc_decaldepth_dist", nullptr);
		distance = value ? clamp(value->GetGenericRep(CVAR_Float).Float, 0.f, 4096.f) : 256.f;
	}
	state.SetMaterial(texture, depthMaterial ? UF_None : UF_Sprite, 0,
		blast ? CLAMP_NOFILTER_XY : clampMode, translation,
		depthMaterial && distance == 0.f && tint == 0.f ? SHADER_Default : overrideShader);
	if (distance > 0.f || tint > 0.f)
	{
		// RGB555 and an 8-bit tint amount fit exactly in a float.
		const unsigned packed = ((surfaceColor.r >> 3) << 18) | ((surfaceColor.g >> 3) << 13) |
			((surfaceColor.b >> 3) << 8) | unsigned(tint * 255.f + 0.5f);
		const auto fade = FindCVar("hc_decaldepth_fade", nullptr);
		state.SetDetailParms(distance * distance, float(packed), -depth,
			fade ? clamp(fade->GetGenericRep(CVAR_Float).Float, 0.f, 1.f) : 0.25f);
	}
}

void HWDecal::DrawDecal(HWDrawInfo *di, FRenderState &state)
{
	PalEntry DecalColor;
	// HEADoom fake-light wall glow: brightens the wall under it (wall * (1 + glow * color * alpha)) like a light,
	// instead of adding a colored haze. Alpha is folded into the color, since this blend ignores it.
	// a haze (an additive light's glow, SprayLightDecal) stays a plain tinted additive decal
	const bool lightglow = !decal->HazeGlow && decal->AlphaColor != 0 && (decal->RenderFlags & RF_FULLBRIGHT) && decal->RenderStyle.BlendOp == STYLEOP_Add && decal->RenderStyle.DestAlpha == STYLEALPHA_One;
	FRenderStyle style = decal->RenderStyle;
	float drawalpha = alpha;
	// alpha color only has an effect when using an alpha texture.
	if (decal->RenderStyle.Flags & (STYLEF_RedIsAlpha | STYLEF_ColorIsFixed))
	{
		DecalColor = decal->AlphaColor | 0xff000000;
	}
	else if (decal->AlphaColor != 0 && decal->RenderStyle.BlendOp == STYLEOP_Add && decal->RenderStyle.DestAlpha == STYLEALPHA_One)
	{
		// HEADoom: additive decal with a shade tints the texture (fake-light wall glows); AddShaded darkened walls here
		DecalColor = decal->AlphaColor | 0xff000000;
		if (lightglow)
		{
			const float a = clamp(alpha, 0.f, 1.f);
			DecalColor = PalEntry(255, uint8_t(DecalColor.r * a), uint8_t(DecalColor.g * a), uint8_t(DecalColor.b * a));
			style.SrcAlpha = STYLEALPHA_DstCol;
			drawalpha = 1.f;
		}
	}
	else
		DecalColor = 0xffffffff;

	if (!di->isFullbrightScene()) DecalColor = DecalColor.Modulate(frontsector->GetRenderSpecialColor(sector_t::sprites));

	state.SetObjectColor(DecalColor);

	state.SetLightIndex(dynlightindex);

	// add light probe contribution
	if (di->Level->LightProbes.Size() > 0)
	{
		double x, y;
		decal->GetXY(decal->Side, x, y);
		LightProbe *probe = FindLightProbe(di->Level, x, y, decal->GetRealZ(decal->Side) * 0.5);
		if (probe)
		{
			state.SetDynLight(probe->Red, probe->Green, probe->Blue);
		}
	}

	state.SetTextureMode(decal->RenderStyle);
	state.SetRenderStyle(style);
	HC_BindDecalMaterial(state, texture, CLAMP_XY, decal->Translation, -1,
		IsWallHoleOverlay(texture) ? PalEntry(decal->AlphaColor) : PalEntry(0u));


	// If srcalpha is one it looks better with a higher alpha threshold
	if (decal->RenderStyle.SrcAlpha == STYLEALPHA_One) state.AlphaFunc(Alpha_GEqual, gl_mask_sprite_threshold);
	else state.AlphaFunc(Alpha_Greater, 0.f);


	SetColor(state, di->Level, di->lightmode, lightlevel, rellight, di->isFullbrightScene(), Colormap, drawalpha);
	// for additively drawn decals we must temporarily set the fog color to black.
	PalEntry fc = state.GetFogColor();
	if (decal->RenderStyle.BlendOp == STYLEOP_Add && decal->RenderStyle.DestAlpha == STYLEALPHA_One)
	{
		state.SetFog(0, -1);
	}

	state.SetNormal(Normal);

	if (lightlist == nullptr)
	{
		state.Draw(DT_TriangleStrip, vertindex, 4);
	}
	else
	{
		auto &lightlist = *this->lightlist;

		for (unsigned k = 0; k < lightlist.Size(); k++)
		{
			secplane_t &lowplane = k == lightlist.Size() - 1 ? frontsector->floorplane : lightlist[k + 1].plane;

			float low1 = lowplane.ZatPoint(dv[1].x, dv[1].y);
			float low2 = lowplane.ZatPoint(dv[2].x, dv[2].y);

			if (low1 < dv[1].z || low2 < dv[2].z)
			{
				int thisll = lightlist[k].caster != nullptr ? RescaleLightLevel(*lightlist[k].p_lightlevel) : lightlevel;
				FColormap thiscm;
				thiscm.FadeColor = Colormap.FadeColor;
				CopyFrom3DLight(thiscm, &lightlist[k]);
				SetColor(state, di->Level, di->lightmode, thisll, rellight, di->isFullbrightScene(), thiscm, drawalpha);
				if (di->Level->flags3 & LEVEL3_NOCOLOREDSPRITELIGHTING) thiscm.Decolorize();
				SetFog(state, di->Level, di->lightmode, thisll, rellight, di->isFullbrightScene(), &thiscm, false);
				SetSplitPlanes(state, lightlist[k].plane, lowplane);

				state.Draw(DT_TriangleStrip, vertindex, 4);
			}
			if (low1 <= dv[0].z && low2 <= dv[3].z) break;
		}
	}

	rendered_decals++;
	state.SetTextureMode(TM_NORMAL);
	state.SetObjectColor(0xffffffff);
	state.SetFog(fc, -1);
	state.SetDynLight(0, 0, 0);
}

//==========================================================================
//
//
//
//==========================================================================
// HEADoom fake-light wall glows (SprayLightDecal: additive, shaded, fullbright)
static bool HC_IsGlowDecal(HWDecal *d) { return d->decal->AlphaColor != 0 && d->decal->RenderStyle.BlendOp == STYLEOP_Add && (d->decal->RenderFlags & RF_FULLBRIGHT); }

// Batched wall glows: each glow is its own draw call (about 0.6 us, 155 in MAPLIGHT). Runs of light glows that differ
// only in color are drawn as one: the color DrawDecal would give the glow goes into its vertices (lu, lv = red, green;
// lindex = -1 - blue, still below 0 so no lightmap is read) and main.fp multiplies the texel by it when uTextureMode has
// HC_TEXF_VERTEXTINT. Same state, same blend: same picture. Glows with a light list (3D floor splits), a dynamic light
// or light probes keep DrawDecal. A haze (plain additive glow) batches too: its alpha goes into the vertex color, which
// gives the same sum (rgb * a * texel alpha) when the alpha test is "greater than 0" (style alpha not One).
static const int HC_TEXF_VERTEXTINT = 0x100000;

static PalEntry HC_GlowColor(HWDrawInfo *di, HWDecal *d)	// DecalColor in DrawDecal for a light glow
{
	PalEntry c = d->decal->AlphaColor | 0xff000000;
	const float a = clamp(d->alpha, 0.f, 1.f);
	c = PalEntry(255, uint8_t(c.r * a), uint8_t(c.g * a), uint8_t(c.b * a));
	if (!di->isFullbrightScene()) c = c.Modulate(d->frontsector->GetRenderSpecialColor(sector_t::sprites));
	return c;
}

static bool HC_CanBatch(HWDrawInfo *di, HWDecal *d)
{
	auto dec = d->decal;
	return d->lightlist == nullptr && d->dynlightindex == -1 && di->Level->LightProbes.Size() == 0 &&
		(!dec->HazeGlow || dec->RenderStyle.SrcAlpha != STYLEALPHA_One) &&
		dec->RenderStyle.DestAlpha == STYLEALPHA_One && !(dec->RenderStyle.Flags & (STYLEF_RedIsAlpha | STYLEF_ColorIsFixed)) &&
		HC_GlowColor(di, d).a == 255;	// the batch's object color is opaque white
}

static bool HC_SameBatch(HWDecal *a, HWDecal *b)
{
	return a->texture == b->texture && a->decal->Translation == b->decal->Translation && a->decal->RenderStyle == b->decal->RenderStyle &&
		a->lightlevel == b->lightlevel && a->rellight == b->rellight && a->Colormap == b->Colormap && a->decal->HazeGlow == b->decal->HazeGlow;
}

extern int hc_glow_draws;	// hw_clock.cpp (bench)

// Batch key order for sorting (equal keys = HC_SameBatch). Wall glows were in wall order, so runs broke at almost every
// glow (MAPLIGHT: 155 glows, 106 draws). Glows write no depth and blend as dst * (1 + src), which does not depend on
// draw order, so sorting them gives the same picture with a few draws.
static bool HC_BatchLess(HWDecal *a, HWDecal *b)
{
	auto key = [](HWDecal *d) {
		const FColormap &c = d->Colormap;
		return std::make_tuple(d->decal->HazeGlow, (uintptr_t)d->texture, d->decal->Translation.index(), d->decal->RenderStyle.AsDWORD, d->lightlevel,
			d->rellight, (uint32_t)c.LightColor.d, (uint32_t)c.FadeColor.d, c.Desaturation, c.BlendFactor, c.FogDensity);
	};
	return key(a) < key(b);
}

static void HC_FlushGlowBatch(HWDrawInfo *di, FRenderState &state, TArray<HWDecal *> &batch)
{
	if (batch.Size() > 0) hc_glow_draws++;
	if (batch.Size() == 1) batch[0]->DrawDecal(di, state);
	if (batch.Size() <= 1) { batch.Clear(); return; }
	HWDecal *b0 = batch[0];
	DBaseDecal *dec = b0->decal;
	auto verts = screen->mVertexData->AllocVertices(batch.Size() * 6);
	FFlatVertex *v = verts.first;
	static const int order[6] = { 0, 1, 2, 2, 1, 3 };	// the triangle strip DrawDecal draws, as two triangles
	const bool haze = dec->HazeGlow;
	for (auto d : batch)
	{
		float r, g, b;
		if (haze)	// DrawDecal: object color = tint (modulated), color alpha = alpha; here alpha is folded into the tint
		{
			PalEntry c = d->decal->AlphaColor | 0xff000000;
			if (!di->isFullbrightScene()) c = c.Modulate(d->frontsector->GetRenderSpecialColor(sector_t::sprites));
			r = c.r / 255.f * d->alpha; g = c.g / 255.f * d->alpha; b = c.b / 255.f * d->alpha;
		}
		else
		{
			const PalEntry c = HC_GlowColor(di, d);
			r = c.r / 255.f; g = c.g / 255.f; b = c.b / 255.f;
		}
		for (int k : order) { auto &p = d->dv[k]; (v++)->Set(p.x, p.z, p.y, p.u, p.v, r, g, -1.f - b); }
		rendered_decals++;
	}
	// the state DrawDecal sets for a light glow (a haze keeps its own style)
	FRenderStyle style = dec->RenderStyle;
	if (!haze) style.SrcAlpha = STYLEALPHA_DstCol;
	state.SetObjectColor(0xffffffff);
	state.SetLightIndex(-1);
	state.SetTextureMode(dec->RenderStyle);
	state.SetTextureMode(state.GetTextureMode() | HC_TEXF_VERTEXTINT);
	state.SetRenderStyle(style);
	state.SetMaterial(b0->texture, UF_Sprite, 0, CLAMP_XY, dec->Translation, -1);
	if (dec->RenderStyle.SrcAlpha == STYLEALPHA_One) state.AlphaFunc(Alpha_GEqual, gl_mask_sprite_threshold);
	else state.AlphaFunc(Alpha_Greater, 0.f);
	SetColor(state, di->Level, di->lightmode, b0->lightlevel, b0->rellight, di->isFullbrightScene(), b0->Colormap, 1.f);
	SetFog(state, di->Level, di->lightmode, b0->lightlevel, b0->rellight, di->isFullbrightScene(), &b0->Colormap, false);
	PalEntry fc = state.GetFogColor();
	state.SetFog(0, -1);
	state.SetNormal(b0->Normal);
	state.Draw(DT_Triangles, verts.second, batch.Size() * 6);
	state.SetTextureMode(TM_NORMAL);
	state.SetObjectColor(0xffffffff);
	state.SetFog(fc, -1);
	state.SetDynLight(0, 0, 0);
	batch.Clear();
}

// glows: false = every decal but the fake-light glows (opaque pass), true = only those (HC_DrawGlowDecals)
static void HC_DrawDecalList(HWDrawInfo *di, FRenderState &state, TArray<HWDecal *> &decals, bool glows)
{
	side_t *wall = nullptr;
	bool any = false;
	static TArray<HWDecal *> batch, run;	// render thread only
	batch.Clear();
	for (auto gldecal : decals)
	{
		if (HC_IsGlowDecal(gldecal) != glows) continue;
		const bool canBatch = glows && gl_glowbatch && HC_CanBatch(di, gldecal);
		if (!any)
		{
			any = true;
			state.SetDepthMask(false);
			state.SetTextureClamp(true);
			state.SetDepthBias(-1, -128);
		}
		if (gldecal->decal->Side != wall)
		{
			wall = gldecal->decal->Side;
			if (gldecal->lightlist != nullptr)
			{
				state.EnableSplit(true);
			}
			else
			{
				state.EnableSplit(false);
				SetFog(state, di->Level, di->lightmode, gldecal->lightlevel, gldecal->rellight, di->isFullbrightScene(), &gldecal->Colormap, false);
			}
		}
		if (canBatch) { batch.Push(gldecal); continue; }	// drawn after the loop, sorted into runs
		if (glows) hc_glow_draws++;
		gldecal->DrawDecal(di, state);
	}
	if (batch.Size() > 1) std::sort(&batch[0], &batch[0] + batch.Size(), HC_BatchLess);
	run.Clear();
	if (batch.Size() > 0) state.EnableSplit(false);	// batched glows have no light list (a split decal above may have left it on)
	for (auto d : batch)
	{
		if (run.Size() > 0 && !HC_SameBatch(run[0], d)) HC_FlushGlowBatch(di, state, run);
		run.Push(d);
	}
	HC_FlushGlowBatch(di, state, run);
	if (!any) return;
	state.EnableSplit(false);
	state.ClearDepthBias();
	state.SetTextureMode(TM_NORMAL);
	state.SetDepthMask(true);
	state.SetTextureClamp(false);
}

void HWDrawInfo::DrawDecals(FRenderState &state, TArray<HWDecal *> &decals)
{
	HC_DrawDecalList(this, state, decals, false);
}

// HEADoom: the fake-light wall glows are drawn at the start of the translucent pass, after SSAO, where only the color
// buffer is bound (RenderTranslucent). Drawn with the opaque decals they had to switch the SSAO normal/fog buffers off
// and on, which ends and restarts the Vulkan render pass (badlight3: +0.6 ms). Same picture: the glow (wall x (1 + glow))
// and SSAO (wall x occlusion) both multiply, so their order does not matter.
void HC_DrawGlowDecals(HWDrawInfo *di, FRenderState &state)
{
	state.SetDepthFunc(DF_LEqual);
	HC_DrawDecalList(di, state, di->Decals[0], true);
}

//==========================================================================
//
// This list will never get long, so this code should be ok.
//
//==========================================================================

void HWWall::DrawDecalsForMirror(HWDrawInfo *di, FRenderState &state, TArray<HWDecal *> &decals)
{
	state.SetDepthMask(false);
	state.SetDepthBias(-1, -128);
	SetFog(state, di->Level, di->lightmode, lightlevel, rellight + getExtraLight(), di->isFullbrightScene(), &Colormap, false);
	for (auto gldecal : decals)
	{
		if (gldecal->decal->Side == seg->sidedef)
		{
			gldecal->DrawDecal(di, state);
		}
	}
	state.ClearDepthBias();
	state.SetTextureMode(TM_NORMAL);
	state.SetDepthMask(true);
}

//==========================================================================
//
//
//
//==========================================================================

float hw_GlowDistanceFade(const DVector3& pos, float radius, const DVector3& viewpos);	// hw_dynlightdata.cpp
float HC_FakeLightNow(DObject *glow, double ticfrac);	// a_dynlight.cpp: flicker/off of the light a glow came from

void HWWall::ProcessDecal(HWDrawInfo *di, DBaseDecal *decal, const FVector3 &normal)
{
	line_t * line = seg->linedef;
	side_t * side = seg->sidedef;
	int i;
	float zpos;
	bool flipx, flipy;
	FTextureID decalTile;


	if (decal->RenderFlags & RF_INVISIBLE) return;
	if (type == RENDERWALL_FFBLOCK && texture->isMasked()) return;	// No decals on 3D floors with transparent textures.
	if (seg == nullptr) return;

	// HEADoom fake-light wall glows (SprayLightDecal) fade out like dynamic lights (r_light_distance_cull)
	float glowfade = 1.f;
	if (decal->AlphaColor != 0 && (decal->RenderFlags & RF_FULLBRIGHT) && decal->RenderStyle.BlendOp == STYLEOP_Add)
	{
		double gx, gy;
		decal->GetXY(side, gx, gy);
		const DVector3 gp(gx, gy, decal->GetRealZ(side));
		glowfade = hw_GlowDistanceFade(gp, float(decal->ScaleX * 32.), di->Viewpoint.Pos) * HC_FakeLightNow(decal, di->Viewpoint.TicFrac);
		if (glowfade <= 0.f) return;
	}

	decalTile = decal->PicNum;
	flipx = !!(decal->RenderFlags & RF_XFLIP);
	flipy = !!(decal->RenderFlags & RF_YFLIP);


	auto texture = TexMan.GetGameTexture(decalTile);
	if (texture == NULL) return;
	if (IsWallHoleOverlay(texture) && BigMarkTooShort(decal)) return;


	// the sectors are only used for their texture origin coordinates
	// so we don't need the fake sectors for deep water etc.
	// As this is a completely split wall fragment no further splits are
	// necessary for the decal.
	sector_t *frontsector;

	// for 3d-floor segments use the model sector as reference
	if ((decal->RenderFlags&RF_CLIPMASK) == RF_CLIPMID) frontsector = decal->Sector;
	else frontsector = seg->frontsector;

	switch (decal->RenderFlags & RF_RELMASK)
	{
		default:
			// No valid decal can have this type. If one is encountered anyway
			// it is in some way invalid so skip it.
			return;
			//zpos = decal->z;
			//break;

		case RF_RELUPPER:
			if (type != RENDERWALL_TOP) return;
			if (line->flags & ML_DONTPEGTOP)
			{
				zpos = decal->Z + frontsector->GetPlaneTexZ(sector_t::ceiling);
			}
			else
			{
				zpos = decal->Z + seg->backsector->GetPlaneTexZ(sector_t::ceiling);
			}
			break;
		case RF_RELLOWER:
			if (type != RENDERWALL_BOTTOM) return;
			if (line->flags & ML_DONTPEGBOTTOM)
			{
				zpos = decal->Z + frontsector->GetPlaneTexZ(sector_t::ceiling);
			}
			else
			{
				zpos = decal->Z + seg->backsector->GetPlaneTexZ(sector_t::floor);
			}
			break;
		case RF_RELMID:
			if (type == RENDERWALL_TOP || type == RENDERWALL_BOTTOM) return;
			if (line->flags & ML_DONTPEGBOTTOM)
			{
				zpos = decal->Z + frontsector->GetPlaneTexZ(sector_t::floor);
			}
			else
			{
				zpos = decal->Z + frontsector->GetPlaneTexZ(sector_t::ceiling);
			}
	}

	// now clip the decal to the actual polygon

	float decalwidth = texture->GetDisplayWidth()  * decal->ScaleX;
	float decalheight = texture->GetDisplayHeight() * decal->ScaleY;
	float decallefto = texture->GetDisplayLeftOffset() * decal->ScaleX;
	float decaltopo = texture->GetDisplayTopOffset()  * decal->ScaleY;

	float leftedge = glseg.fracleft * side->TexelLength;
	float linelength = glseg.fracright * side->TexelLength - leftedge;

	// texel index of the decal's left edge
	float decalpixpos = (float)side->TexelLength * decal->LeftDistance - (flipx ? decalwidth - decallefto : decallefto) - leftedge;

	float left, right;
	float lefttex, righttex;

	// decal is off the left edge
	if (decalpixpos < 0)
	{
		left = 0;
		lefttex = -decalpixpos;
	}
	else
	{
		left = decalpixpos;
		lefttex = 0;
	}

	// decal is off the right edge
	if (decalpixpos + decalwidth > linelength)
	{
		right = linelength;
		righttex = right - decalpixpos;
	}
	else
	{
		right = decalpixpos + decalwidth;
		righttex = decalwidth;
	}
	if (right <= left)
		return;	// nothing to draw


	// one texture unit on the wall as vector
	float vx = (glseg.x2 - glseg.x1) / linelength;
	float vy = (glseg.y2 - glseg.y1) / linelength;

	DecalVertex dv[4];
	enum
	{
		LL, UL, LR,	UR
	};
	dv[UL].x = dv[LL].x = glseg.x1 + vx * left;
	dv[UL].y = dv[LL].y = glseg.y1 + vy * left;

	dv[LR].x = dv[UR].x = glseg.x1 + vx * right;
	dv[LR].y = dv[UR].y = glseg.y1 + vy * right;

	zpos += (flipy ? decalheight - decaltopo : decaltopo);

	dv[UL].z = dv[UR].z = zpos;
	dv[LL].z = dv[LR].z = dv[UL].z - decalheight;
	dv[UL].v = dv[UR].v = 0.f;

	float decalscale = float(decal->ScaleX * texture->GetDisplayWidth());
	dv[UL].u = dv[LL].u = lefttex / decalscale;
	dv[LR].u = dv[UR].u = righttex / decalscale;
	dv[LL].v = dv[LR].v = 1.f;

	// now clip to the top plane
	float vzt = (ztop[UL] - ztop[LL]) / linelength;
	float topleft = ztop[LL] + vzt * left;
	float topright = ztop[LL] + vzt * right;

	// completely below the wall
	if (topleft < dv[LL].z && topright < dv[LR].z)
		return;

	if (topleft < dv[UL].z || topright < dv[UR].z)
	{
		// decal has to be clipped at the top
		// let texture clamping handle all extreme cases
		dv[UL].v = (dv[UL].z - topleft) / (dv[UL].z - dv[LL].z)*dv[LL].v;
		dv[UR].v = (dv[UR].z - topright) / (dv[UR].z - dv[LR].z)*dv[LR].v;
		dv[UL].z = topleft;
		dv[UR].z = topright;
	}

	// now clip to the bottom plane
	float vzb = (zbottom[UL] - zbottom[LL]) / linelength;
	float bottomleft = zbottom[LL] + vzb * left;
	float bottomright = zbottom[LL] + vzb * right;

	// completely above the wall
	if (bottomleft > dv[UL].z && bottomright > dv[UR].z)
		return;

	if (bottomleft > dv[LL].z || bottomright > dv[LR].z)
	{
		// decal has to be clipped at the bottom
		// let texture clamping handle all extreme cases
		dv[LL].v = (dv[UL].z - bottomleft) / (dv[UL].z - dv[LL].z)*(dv[LL].v - dv[UL].v) + dv[UL].v;
		dv[LR].v = (dv[UR].z - bottomright) / (dv[UR].z - dv[LR].z)*(dv[LR].v - dv[UR].v) + dv[UR].v;
		dv[LL].z = bottomleft;
		dv[LR].z = bottomright;
	}


	if (flipx)
	{
		for (i = 0; i < 4; i++) dv[i].u = 1.f - dv[i].u;
	}
	if (flipy)
	{
		for (i = 0; i < 4; i++) dv[i].v = 1.f - dv[i].v;
	}

	HWDecal *gldecal = di->AddDecal(type == RENDERWALL_MIRRORSURFACE, IsWallHoleOverlay(texture));
	gldecal->texture = texture;
	gldecal->decal = decal;

	if (decal->RenderFlags & RF_FULLBRIGHT)
	{
		gldecal->lightlevel = 255;
		gldecal->rellight = 0;
		gldecal->dynlightindex = -1;
	}
	else
	{
		gldecal->lightlevel = lightlevel;
		gldecal->rellight = rellight + getExtraLight();
		gldecal->dynlightindex = dynlightindex;
	}

	gldecal->Colormap = Colormap;

	if (di->Level->flags3 & LEVEL3_NOCOLOREDSPRITELIGHTING)
	{
		gldecal->Colormap.Decolorize();
	}

	gldecal->alpha = decal->Alpha * glowfade;
	gldecal->zcenter = zpos - decalheight * 0.5f;
	gldecal->frontsector = frontsector;
	gldecal->Normal = normal;
	gldecal->lightlist = lightlist;
	memcpy(gldecal->dv, dv, sizeof(dv));

	auto verts = screen->mVertexData->AllocVertices(4);
	gldecal->vertindex = verts.second;

	for (i = 0; i < 4; i++)
	{
		verts.first[i].Set(dv[i].x, dv[i].z, dv[i].y, dv[i].u, dv[i].v);
	}
}

//==========================================================================
//
//
//
//==========================================================================

void HWWall::ProcessDecals(HWDrawInfo *di)
{
	if (seg->sidedef != nullptr)
	{
		DBaseDecal *decal = seg->sidedef->AttachedDecals;
		if (decal)
		{
			auto normal = glseg.Normal();	// calculate the normal only once per wall because it requires a square root.
			TArray<DBaseDecal *> overlays;
			for (; decal; decal = decal->WallNext)
			{
				if (type == RENDERWALL_MIRRORSURFACE && IsWallHoleOverlay(TexMan.GetGameTexture(decal->PicNum)))
					overlays.Push(decal);
				else ProcessDecal(di, decal, normal);
			}
			for (auto overlay : overlays) ProcessDecal(di, overlay, normal);
		}
	}
}
