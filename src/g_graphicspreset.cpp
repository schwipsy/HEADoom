/*
** g_graphicspreset.cpp
**
** Graphics presets for the video menus (vid_graphicspreset)
**
**---------------------------------------------------------------------------
**
** Copyright 2026 HEADoom Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** Each preset only touches settings that cost real frame time or memory and
** leaves the game's look alone: the dither, color grading, texture filtering
** mode and the HUD are never changed; dynamic lights only pick their hybrid level
** (hc_dynlightmode) and are never turned back on once set Off. "Max" is the reference
** configuration the game was tuned with.
**
** The render scale steps are 1, 1/2 and 1/3 so every rendered pixel becomes an
** exact block of screen pixels; the dither runs after the upscale, so its
** pattern keeps its size at every scale.
**
** Settings that belong to a mod (destruction quality) are only set when that
** mod is loaded. The blood decal limit follows cl_maxdecals (see g_cvars.cpp).
**
*/

#include "c_cvars.h"
#include "c_dispatch.h"
#include "gamestate.h"
#include "printf.h"
#include "doomstat.h"
#include "d_player.h"
#include "g_game.h"
#include "menu.h"
#include "savegamemanager.h"
#include "v_video.h"
#include "engineerrors.h"
#include "cmdlib.h"
#include "m_misc.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#endif

// From v_video.cpp: called when vid_preferbackend changes while running
extern void (*vid_backendChangedHook)(int backend);
void G_DoSaveGame(bool okForQuicksave, bool forceQuicksave, FString filename, const char *description);
DMenu *CreateMessageBoxMenu(DMenu *parent, const char *message, int messagemode, bool playsound, FName action, void (*handler)());

//==========================================================================
//
// Renderer restart
//
// The renderer can't be switched while the game runs, so changing it offers
// to restart: the game saves to a "rendererswitch" slot, starts a new copy of
// itself with the same command line plus -loadgame, and quits. The player is
// back where they were after a few seconds.
//
//==========================================================================

static bool SuppressBackendPrompt;

// BACKEND_* value of the renderer that is actually running
static int RunningBackend()
{
	if (screen == nullptr) return vid_preferbackend;
	switch (screen->Backend())
	{
	case 0: return BACKEND_OPENGLES;
	case 1: return BACKEND_VULKAN;
	default: return BACKEND_OPENGL;
	}
}

#ifdef _WIN32
static void QuoteArg(std::wstring &out, const wchar_t *arg)
{
	out += L'"';
	for (const wchar_t *p = arg; *p; p++)
	{
		if (*p == L'"') out += L'\\';
		out += *p;
	}
	out += L'"';
}
#endif

static void RestartGame()
{
#ifdef _WIN32
	FString saveFile;
	if (gamestate == GS_LEVEL && !netgame && !demoplayback && usergame &&
		players[consoleplayer].mo != nullptr && players[consoleplayer].health > 0)
	{
		saveFile = G_BuildSaveName("rendererswitch");
		G_DoSaveGame(false, false, saveFile, "Renderer switch");
		if (!FileExists(saveFile)) saveFile = "";
	}
	M_SaveDefaults(nullptr);

	wchar_t exePath[MAX_PATH];
	GetModuleFileNameW(nullptr, exePath, MAX_PATH);

	// Same arguments as this run, minus an old -loadgame
	std::wstring cmd;
	QuoteArg(cmd, exePath);
	int argc = 0;
	wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	for (int i = 1; argv != nullptr && i < argc; i++)
	{
		if (_wcsicmp(argv[i], L"-loadgame") == 0)
		{
			i++;
			continue;
		}
		cmd += L' ';
		QuoteArg(cmd, argv[i]);
	}
	if (argv != nullptr) LocalFree(argv);
	if (saveFile.IsNotEmpty())
	{
		cmd += L" -loadgame ";
		QuoteArg(cmd, L"rendererswitch");	// -loadgame looks in the save folder
	}

	STARTUPINFOW si = { sizeof(si) };
	PROCESS_INFORMATION pi = {};
	if (!CreateProcessW(exePath, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
	{
		Printf(TEXTCOLOR_RED "Could not restart the game. Please restart it by hand.\n");
		return;
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	throw CExitEvent(0);
#else
	Printf("Please restart the game to use the new renderer.\n");
#endif
}

static const char *PotatoText =
	"POTATO MODE\n\n"
	"The GLES renderer is the game's potato mode. "
	"It runs on almost anything, but some shaders and effects "
	"are lost and the game will look simpler than intended.";

// Shows the restart prompt (and the potato mode warning when GLES is picked)
static void PromptRendererChange(int backend)
{
	if (gamestate == GS_STARTUP)
		return;
	if (menuactive == MENU_Off || CurrentMenu == nullptr)
	{
		if (backend != RunningBackend()) Printf("Changing the renderer requires a restart.\n");
		return;
	}
	const bool needsRestart = backend != RunningBackend();
	const bool potato = backend == BACKEND_OPENGLES;
	if (!needsRestart && !potato)
		return;

	FString text;
	if (potato) text = PotatoText;
	if (needsRestart)
	{
		if (text.IsNotEmpty()) text += "\n\n";
		text += "The renderer change needs a restart. ";
		if (netgame) text += "Restart the game to use it.";
		else text += "Restart now? You will be back where you are.";
	}
	const bool ask = needsRestart && !netgame;
	auto restart = []()
	{
		M_ClearMenus();
		RestartGame();
	};
	DMenu *box = CreateMessageBoxMenu(CurrentMenu, text.GetChars(), ask ? 0 : 1, false, NAME_None, ask ? +restart : nullptr);
	M_ActivateMenu(box);
}

static void OnBackendChanged(int backend)
{
	if (!SuppressBackendPrompt)
		PromptRendererChange(backend);
}

static struct FBackendHookInstaller
{
	FBackendHookInstaller() { vid_backendChangedHook = OnBackendChanged; }
} BackendHookInstaller;

constexpr int PotatoPreset = 6;

static bool UsesGLES(int preset)
{
	return preset == 1 || preset == PotatoPreset;
}

struct FPresetSetting
{
	const char *CVar;
	const char *Values[5];	// Very Low, Low, Medium, High, Max
	const char *PotatoValue = nullptr;

	const char *ValueFor(int preset) const
	{
		if (preset == PotatoPreset) return PotatoValue ? PotatoValue : Values[0];
		return Values[preset - 1];
	}
};

static const FPresetSetting PresetSettings[] =
{
	{ "hc_autonormal",       { "0", "0", "1", "1", "1" }, "0" },
	{ "hc_autolighting",     { "0", "1", "1", "1", "1" }, "0" },
	{ "hc_texscale",         { "100", "100", "100", "100", "100" }, "50" },
	{ "hc_texscale_actors",  { "100", "100", "100", "100", "100" }, "50" },
	{ "hc_texscale_weapons", { "100", "100", "100", "100", "100" }, "50" },

	// 3D render resolution (the HUD stays at full resolution)
	{ "vid_scalefactor",				{ "0.334", "0.5", "0.5", "1", "1" } },
	{ "vid_scale_linear",				{ "0", "0", "0", "0", "0" } },

	// Ambient occlusion: the most expensive effect, but it also sets how dark the
	// game looks, so every preset keeps it (Very Low uses the GLES version)
	{ "gl_ssao",						{ "1", "1", "1", "2", "3" } },
	{ "gl_ssao_portals",				{ "0", "1", "2", "3", "4" } },

	// Dynamic light shadows
	{ "gl_light_shadowmap",				{ "0", "0", "1", "1", "1" } },
	{ "gl_shadowmap_quality",			{ "128", "128", "128", "256", "512" } },
	{ "gl_shadowmap_filter",			{ "0", "0", "0", "0", "3" } },

	{ "hc_decaldepth",              { "0", "1", "1", "1", "1" } },

	// Glow and lens
	{ "gl_bloom",						{ "0", "0", "1", "1", "1" } },
	{ "gl_lens",						{ "0", "0", "1", "1", "1" } },

	{ "r_extralights",       { "0", "0", "0", "0", "0" } },

	// Which things dynamic lights also light
	{ "gl_light_particles",				{ "0", "0", "1", "1", "1" } },
	{ "gl_light_sprites",				{ "0", "1", "1", "1", "1" } },

	// Sprite shadows: who casts them (2 = every thing) and how (hc_shadows_mode: 0 off, 1 simple, 2 complex)
	{ "r_actorspriteshadow",			{ "2", "2", "2", "2", "2" } },
	{ "hc_shadows_mode",				{ "0", "1", "2", "2", "2" } },

	// Dynamic lights (hc_dynlightmode below): 1 Low, 2 Medium = hybrid, 3 High = all dynamic. Off stays Off.
	{ "hc_dynlightmode",				{ "1", "1", "2", "2", "3" } },

	// Mirrors seen through another portal (stacked sectors, line portals)
	{ "gl_mirror_nested",				{ "0", "0", "0", "0", "1" } },

	{ "gl_texture_filter_anisotropic",	{ "2", "4", "8", "16", "16" } },

	// Decals and particles
	{ "cl_maxdecals",					{ "1000", "2500", "5000", "7500", "10000" } },
	{ "r_maxparticles",					{ "1250", "2500", "5000", "7500", "10000" } },
	{ "hc_smokelimit",					{ "5", "10", "15", "20", "25" } },
	{ "hc_maxsmoke",					{ "15", "25", "40", "60", "80" } },
	{ "hc_maxsmokepuffs",				{ "30", "60", "150", "250", "400" } },
	{ "hc_smokedist",					{ "800", "1000", "1500", "2000", "3000" } },
	{ "hc_ambientsmoke",				{ "0", "0", "1", "1", "2" } },
	{ "hc_maxcasings",					{ "30", "60", "100", "200", "400" } },
	{ "hc_maxdebris",					{ "100", "200", "350", "500", "800" } },
	{ "hc_maxhitdebris",				{ "40", "80", "150", "250", "400" } },
	{ "hc_maxpaper",					{ "50", "100", "150", "250", "400" } },
	{ "hc_maxdirt",					{ "40", "80", "150", "250", "400" } },
	{ "hc_maxgibdecals",				{ "100", "200", "300", "500", "800" } },
	{ "hc_fxspawnrate",					{ "8", "12", "16", "24", "0" } },
	{ "hc_tickscale",					{ "4", "3", "0", "0", "0" } },
	{ "hc_tickscalerange",				{ "1200", "1500", "1500", "1500", "1500" } },
	{ "hc_debrisdist",					{ "800", "1000", "1500", "2000", "3000" } },
	{ "hc_hitdebrisdist",				{ "500", "700", "1000", "1400", "2000" } },
	{ "hc_fxinteract",					{ "0", "0", "1", "1", "1" } },	// Low: nothing pushable, smoke stays particles
	{ "r_particlethin",					{ "2", "2", "1", "1", "1" } },

	// Destruction effect quality
	{ "dissolve_canvas_quality",		{ "10", "10", "20", "20", "20" } },
	{ "dissolve_patch_density",			{ "10", "10", "20", "20", "20" } },

	// Off at every level; listed so a preset undoes them if they were turned on
	{ "gl_multisample",					{ "1", "1", "1", "1", "1" } },
	{ "gl_fxaa",						{ "0", "0", "0", "0", "0" } },
};

// HEADoom dynamic lights menu: 0 Off (fake lights only), 1 Low (hybrid, crossfade 500), 2 Medium (hybrid,
// crossfade 900), 3 High (all dynamic). Writes r_dynlights and the mod's hc_fakelights_hybrid / _hybridfade.
EXTERN_CVAR(Bool, r_dynlights)
CUSTOM_CVAR(Int, hc_dynlightmode, 2, CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL)
{
	if (self < 0 || self > 3)
	{
		self = self < 0 ? 0 : 3;
		return;
	}
	r_dynlights = self > 0;
	if (self == 0) return;
	static const char *fade[] = { "", "500", "900", "" };
	UCVarValue v;
	if (FBaseCVar *h = FindCVar("hc_fakelights_hybrid", nullptr)) { v.String = self < 3 ? "1" : "0"; h->SetGenericRep(v, CVAR_String); }
	if (FBaseCVar *f = FindCVar("hc_fakelights_hybridfade", nullptr); f && self < 3) { v.String = fade[self]; f->SetGenericRep(v, CVAR_String); }
}

// Presets never turn dynamic lights back on: with them Off the preset skips (and ignores) hc_dynlightmode.
static bool DynLightsOff(const char *name, FBaseCVar *cvar)
{
	return !stricmp(name, "hc_dynlightmode") && cvar->GetGenericRep(CVAR_Int).Int == 0;
}

static void ApplyGraphicsPreset(int preset)
{
	if (preset < 1 || preset > PotatoPreset)
		return;
	for (const auto &setting : PresetSettings)
	{
		FBaseCVar *cvar = FindCVar(setting.CVar, nullptr);
		if (cvar == nullptr || DynLightsOff(setting.CVar, cvar))
			continue;
		UCVarValue value;
		value.String = setting.ValueFor(preset);
		cvar->SetGenericRep(value, CVAR_String);
	}

	// Potato and Very Low use GLES. The other presets switch from GLES to
	// Vulkan. Takes effect on restart.
	const int current = vid_preferbackend;
	const int wanted = UsesGLES(preset) ? BACKEND_OPENGLES : (current == BACKEND_OPENGLES ? BACKEND_VULKAN : current);
	if (wanted != current)
	{
		SuppressBackendPrompt = true;
		vid_preferbackend = wanted;
		SuppressBackendPrompt = false;
	}
	// Both GLES presets show the warning, even when already running GLES.
	if (wanted != current || UsesGLES(preset))
		PromptRendererChange(wanted);
}

// 0 = Custom (nothing applied), 1 = Very Low ... 5 = Max, 6 = Potato. The defaults of the
// settings it controls are the Medium values.
CUSTOM_CVAR(Int, vid_graphicspreset, 3, CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL)
{
	if (self < 0 || self > PotatoPreset)
	{
		self = 0;
		return;
	}
	// Loading the config must not overwrite the settings saved with it
	if (gamestate == GS_STARTUP)
		return;
	ApplyGraphicsPreset(self);
}

// Settings of the preset that differ from what is set now (nullptr = none).
// Values are compared as numbers, since the cvars store them in their own format.
static const char *FirstPresetMismatch(int preset, FString *current = nullptr)
{
	for (const auto &setting : PresetSettings)
	{
		FBaseCVar *cvar = FindCVar(setting.CVar, nullptr);
		if (cvar == nullptr || DynLightsOff(setting.CVar, cvar))
			continue;
		const double want = atof(setting.ValueFor(preset));
		const double have = cvar->GetGenericRep(CVAR_Float).Float;
		if (fabs(want - have) > 0.001)
		{
			if (current) *current = cvar->GetHumanString();
			return setting.CVar;
		}
	}
	// Potato and Very Low select GLES. The other presets use OpenGL or Vulkan.
	if (UsesGLES(preset) != (vid_preferbackend == BACKEND_OPENGLES))
	{
		if (current) current->Format("%d", *vid_preferbackend);
		return "vid_preferbackend";
	}
	return nullptr;
}

// Runs every tic: once a setting the preset controls is changed by hand (menu,
// console or a mod), the preset shows as Custom.
void G_GraphicsPresetTicker()
{
	if (gamestate == GS_STARTUP)
		return;
	if (!r_dynlights && hc_dynlightmode != 0)
		hc_dynlightmode = 0;	// lights turned off elsewhere (console, old config): the menu shows Off
	if (vid_graphicspreset < 1 || vid_graphicspreset > PotatoPreset)
		return;
	if (FirstPresetMismatch(vid_graphicspreset) != nullptr)
		vid_graphicspreset = 0;
}

CCMD(vid_presetmismatch)
{
	for (int i = 1; i <= PotatoPreset; i++)
	{
		FString cur;
		const char *name = FirstPresetMismatch(i, &cur);
		if (name) Printf("preset %d: %s is %s\n", i, name, cur.GetChars());
		else Printf("preset %d: matches\n", i);
	}
}

CCMD(vid_listpresetsettings)
{
	static const char *names[] = { "Very Low", "Low", "Medium", "High", "Max" };
	for (int i = 0; i < 5; i++)
	{
		Printf("%s:\n", names[i]);
		for (const auto &setting : PresetSettings)
			Printf("  %s %s%s\n", setting.CVar, setting.Values[i], FindCVar(setting.CVar, nullptr) ? "" : " (not loaded)");
	}
}
