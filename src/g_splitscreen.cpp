//
// Local splitscreen co-op.
//
// Extra local players are regular player slots that use the bot plumbing to
// get their per-tic commands, but instead of the bot AI their commands are
// built from one specific gamepad that is read directly (i_splitpad.h).
// Player 1 keeps the normal keyboard/mouse/gamepad input; controllers that
// belong to the other players are ignored by the normal input system.
//
// SPDX-License-Identifier: GPL-3.0-or-later
//

#include <math.h>

#include "c_dispatch.h"
#include "d_player.h"
#include "d_netinf.h"
#include "doomstat.h"
#include "g_levellocals.h"
#include "b_bot.h"
#include "i_splitpad.h"
#include "g_splitscreen.h"
#include "d_eventbase.h"
#include "vm.h"
#include "printf.h"
#include "d_protocol.h"
#include "d_event.h"
#include "g_game.h"
#include "actor.h"
#include "actorinlines.h"
#include "p_local.h"
#include "p_checkposition.h"
#include "sbar.h"
#include "menustate.h"
#include "c_bind.h"
#include "keydef.h"
#include "d_net.h"
#include "events.h"

uint32_t I_SplitscreenReservedPads = 0;
FSplitFrame gSplitFrame;

#ifndef _WIN32
bool I_GetSplitPadState(int pad, FSplitPadState& out)
{
	out = {};
	return false; // TODO: SDL game controller path for Linux/macOS
}
#endif

extern int forwardmove[2], sidemove[2];
void SelectWeapon(int player, int slot);

CVAR(Float, splitscreen_deadzone, 0.24f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Float, splitscreen_lookspeed, 1.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Bool, splitscreen_invertlook, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

static uint16_t PrevButtons[SPLITPAD_MAX];
static bool CrouchToggle[SPLITPAD_MAX];

// Switching weapons changes the game, so online it has to go through the network.
static void SplitSelectWeapon(int pnum, int slot)
{
	if (!netgame)
	{
		SelectWeapon(pnum, slot);
		return;
	}
	Net_WriteInt8(DEM_SPLITWEAPON);
	Net_WriteInt8(pnum);
	Net_WriteInt8(slot);
}

static float StickAxis(int16_t raw)
{
	const float dz = clamp((float)splitscreen_deadzone, 0.f, 0.9f);
	float v = raw / 32767.f;
	const float mag = fabsf(v);
	if (mag <= dz)
		return 0.f;
	v = copysignf((mag - dz) / (1.f - dz), v);
	return clamp(v, -1.f, 1.f);
}

//==========================================================================
//
// Builds one tic of input for a splitscreen player from its controller.
// Default layout (Xbox names):
//   left stick move, right stick look, RT fire, LT alt-fire, A jump,
//   B crouch (toggle), Y use, X reload, LB / RB ability 1 / 2 (both: 3),
//   d-pad left / right previous / next weapon, right stick click zoom,
//   Start main menu.
//
//==========================================================================

void G_BuildSplitscreenCmd(int pad, player_t* player, usercmd_t* cmd)
{
	if (pad < 0 || pad >= SPLITPAD_MAX)
		return;

	FSplitPadState s;
	if (!I_GetSplitPadState(pad, s) || !s.connected)
	{
		PrevButtons[pad] = 0;
		return;
	}

	// Pitch limits normally arrive over the network for the local player only;
	// without them this player's pitch is clamped to 0.
	// Online DBot::Think copies them from the owner on every PC instead.
	if (!netgame)
	{
		player->MinPitch = players[consoleplayer].MinPitch;
		player->MaxPitch = players[consoleplayer].MaxPitch;
	}

	const uint16_t PrevButtonsBeforeTic = PrevButtons[pad];
	const uint16_t pressed = s.buttons & ~PrevButtons[pad];
	PrevButtons[pad] = s.buttons;

	// In a menu: the controller drives the menu instead (see g_splitmenu.cpp).
	if (G_SplitMenuOpen(int(player - players)))
		return;

	const float lx = StickAxis(s.lx), ly = StickAxis(s.ly);
	const float rx = StickAxis(s.rx), ry = StickAxis(s.ry);

	cmd->buttons |= BT_RUN;
	// G_BuildTiccmd shifts its movement left by 8 before sending, so do the same.
	cmd->forwardmove = (int16_t)clamp(ly * forwardmove[1] * 256.f, -32767.f, 32767.f);
	cmd->sidemove = (int16_t)clamp(lx * sidemove[1] * 256.f, -32767.f, 32767.f);

	// Same scale as the engine's analog look (ANALOG_LOOK_BASE = 1280 per tic at full tilt).
	const float look = 1280.f * splitscreen_lookspeed;
	cmd->yaw = (int16_t)clamp(-rx * fabsf(rx) * look, -32767.f, 32767.f);
	cmd->pitch = (int16_t)clamp((splitscreen_invertlook ? -ry : ry) * fabsf(ry) * look * 0.6f, -32767.f, 32767.f);

	const int pnum = int(player - players);
	const uint16_t released = PrevButtonsBeforeTic & ~s.buttons;

	if (s.rt > 64) cmd->buttons |= BT_ATTACK;
	if (s.lt > 64) cmd->buttons |= BT_ALTATTACK;
	if (s.buttons & SPLITPAD_A) cmd->buttons |= BT_JUMP;
	if (pressed & SPLITPAD_B) CrouchToggle[pad] = !CrouchToggle[pad];
	if (player->playerstate != PST_LIVE) CrouchToggle[pad] = false;
	if (CrouchToggle[pad]) cmd->buttons |= BT_CROUCH;
	if (s.buttons & SPLITPAD_Y) cmd->buttons |= BT_USE;
	if (s.buttons & SPLITPAD_X) cmd->buttons |= BT_RELOAD;
	if (s.buttons & SPLITPAD_RTHUMB) cmd->buttons |= BT_ZOOM;

	if (pressed & SPLITPAD_DPAD_RIGHT) SplitSelectWeapon(pnum, WST_NEXT);
	if (pressed & SPLITPAD_DPAD_LEFT) SplitSelectWeapon(pnum, WST_PREV);

	// Abilities (pointsystem): LB = 1, RB = 2, both together = 3 (the mod resolves the combo).
	if (pressed & SPLITPAD_LB) G_QueueSplitNetEvent(pnum, "ability_down", 1, 0, 0, false);
	if (released & SPLITPAD_LB) G_QueueSplitNetEvent(pnum, "ability_up", 1, 0, 0, false);
	if (pressed & SPLITPAD_RB) G_QueueSplitNetEvent(pnum, "ability_down", 2, 0, 0, false);
	if (released & SPLITPAD_RB) G_QueueSplitNetEvent(pnum, "ability_up", 2, 0, 0, false);

	// Start: main menu (shared).
	if ((pressed & SPLITPAD_START) && menuactive == MENU_Off)
		C_DoCommand("menu_main");

	// Dead: fire, jump or use respawns.
	if (player->playerstate == PST_DEAD && (s.rt > 64 || (s.buttons & (SPLITPAD_A | SPLITPAD_Y))))
		cmd->buttons |= BT_USE;
}

//==========================================================================
//
// Local players: player 1 (consoleplayer) plus every splitscreen player.
//
//==========================================================================

int G_GetLocalPlayers(int out[MAXPLAYERS])
{
	int count = 0;
	out[count++] = consoleplayer;
	for (int i = 0; i < MAXPLAYERS; i++)
	{
		if (i != consoleplayer && playeringame[i] && players[i].Bot != nullptr && players[i].Bot->LocalPad >= 0)
			out[count++] = i;
	}
	return count;
}

static int FindSplitscreenPlayer(int pad)
{
	for (int i = 0; i < MAXPLAYERS; i++)
	{
		if (playeringame[i] && players[i].Bot != nullptr && players[i].Bot->LocalPad == pad)
			return i;
	}
	return -1;
}

//==========================================================================
//
// Moves a freshly joined player next to player 1, so late joiners do not
// appear at the map start (maps usually have only a player 1 start).
// Leaves the player where it spawned if no free visible spot is found.
//
//==========================================================================

static void PlaceBesidePlayer(AActor* mo, AActor* anchor)
{
	if (mo == nullptr || anchor == nullptr || mo == anchor)
		return;

	const double dist = anchor->radius + mo->radius + 16.;
	// Left, right, behind, then the diagonals and front.
	static const double offsets[] = { 90., -90., 180., 135., -135., 45., -45., 0. };
	const DVector3 oldpos = mo->Pos();

	for (double off : offsets)
	{
		const DAngle ang = anchor->Angles.Yaw + DAngle::fromDeg(off);
		const DVector2 pos = anchor->Pos().XY() + ang.ToVector(dist);

		FCheckPosition tm;
		if (!P_CheckPosition(mo, pos, tm))
			continue;
		if (tm.ceilingz - tm.floorz < mo->Height)
			continue;
		if (fabs(tm.floorz - anchor->Z()) > mo->MaxStepHeight)
			continue;

		if (!P_TeleportMove(mo, DVector3(pos.X, pos.Y, tm.floorz), false))
			continue;
		if (!P_CheckSight(anchor, mo, SF_IGNOREVISIBILITY))
		{
			P_TeleportMove(mo, oldpos, false);
			continue;
		}
		mo->Angles.Yaw = anchor->Angles.Yaw;
		mo->ClearInterpolation();
		return;
	}
}

//==========================================================================
//
// Adds a splitscreen player driven by controller 'pad'.
//
//==========================================================================

CVAR(Bool, splitscreen_join_copyinventory, true, CVAR_ARCHIVE)

// Online: pads whose DEM_SPLITJOIN was sent but has not come back yet.
static uint32_t SplitJoinPending = 0;

// Adds the player on this PC. owner = the player whose controller drives it.
static bool DoAddSplitPlayer(int owner, int pad, bool copyinv, const char* info)
{
	if (gamestate != GS_LEVEL || primaryLevel == nullptr || owner < 0 || owner >= MAXPLAYERS || !playeringame[owner])
		return false;
	int slot = -1;
	for (int i = 0; i < MAXPLAYERS && slot < 0; i++)
	{
		if (!playeringame[i])
			slot = i;
	}
	if (slot < 0)
		return false;

	botskill_t skill = {};
	TArray<uint8_t> buf;
	buf.Resize((unsigned)strlen(info) + 1);
	memcpy(buf.Data(), info, buf.Size());
	if (!primaryLevel->BotInfo.DoAddBot(primaryLevel, TArrayView<uint8_t>(buf.Data(), buf.Size()), skill))
		return false;
	if (players[slot].Bot == nullptr)
		return false;

	if (netgame)
		players[slot].Bot->SplitOwner = owner;
	if (owner == consoleplayer)
	{
		players[slot].Bot->LocalPad = pad;
		I_SplitscreenReservedPads |= 1u << pad;
	}
	PlaceBesidePlayer(players[slot].mo, players[owner].mo);
	if (copyinv && players[owner].mo != nullptr && players[slot].mo != nullptr)
	{
		// The new player gets a copy of its owner's inventory, with full health and magazines.
		IFVM(PlayerPawn, SplitCopyInventoryFrom)
		{
			VMValue params[] = { players[slot].mo, players[owner].mo };
			VMCall(func, params, 2, nullptr, 0);
		}
	}
	return true;
}

bool G_AddSplitscreenPlayer(int pad, bool force = false)
{
	if (gamestate != GS_LEVEL || deathmatch || primaryLevel == nullptr)
	{
		Printf("Splitscreen players can only join a co-op game in progress.\n");
		return false;
	}
	if (pad < 0 || pad >= SPLITPAD_MAX)
		return false;
	if (FindSplitscreenPlayer(pad) >= 0 || (SplitJoinPending & (1u << pad)))
	{
		Printf("Controller %d is already playing.\n", pad + 1);
		return false;
	}
	FSplitPadState s;
	if (!force && (!I_GetSplitPadState(pad, s) || !s.connected))
	{
		Printf("Controller %d is not connected.\n", pad + 1);
		return false;
	}

	int locals[MAXPLAYERS];
	const int count = G_GetLocalPlayers(locals);
	if (count >= 4)
	{
		Printf("Splitscreen supports up to 4 players.\n");
		return false;
	}

	static const char* const colors[] = { "40 cf 00", "bf 00 00", "00 00 ff", "ff ff 00" };
	// Start from player 1's userinfo so per-player mod settings (user cvars) match
	// what player 1 configured, then give this player their own name and color.
	FString info = D_GetUserInfoStrings(consoleplayer, false);
	info.AppendFormat("\\name\\%s %d\\color\\%s", netgame ? players[consoleplayer].userinfo.GetName() : "Player", count + 1, colors[count & 3]);

	if (!netgame)
		return DoAddSplitPlayer(consoleplayer, pad, splitscreen_join_copyinventory, info.GetChars());

	// Online every PC adds the player when this comes back (G_SplitNetCommand).
	Net_WriteInt8(DEM_SPLITJOIN);
	Net_WriteInt8(pad);
	Net_WriteInt8(splitscreen_join_copyinventory);
	Net_WriteString(info.GetChars());
	SplitJoinPending |= 1u << pad;
	return true;
}

// Leave like a disconnecting network player. Unlike FCajunMaster::ClearPlayer
// this keeps the slot's userinfo alive: mods may hold per-player CVar
// references to it, and destroying them would leave those dangling.
static void RemoveSplitPlayer(int pnum)
{
	G_DoPlayerPop(pnum);
	ST_ReleaseSplitStatusBar(pnum);
	if (players[pnum].Bot != nullptr)
	{
		if (players[pnum].Bot->LocalPad >= 0)
			I_SplitscreenReservedPads &= ~(1u << players[pnum].Bot->LocalPad);
		players[pnum].Bot->Destroy();
		players[pnum].Bot = nullptr;
	}
}

void G_RemoveSplitscreenPlayer(int pad)
{
	const int pnum = FindSplitscreenPlayer(pad);
	if (pnum < 0 || primaryLevel == nullptr)
		return;
	if (!netgame)
	{
		RemoveSplitPlayer(pnum);
		return;
	}
	Net_WriteInt8(DEM_SPLITLEAVE);
	Net_WriteInt8(pnum);
}

// A player left the online game: their splitscreen players go with them.
void G_RemoveSplitPlayersOf(int owner)
{
	for (int i = 0; i < MAXPLAYERS; i++)
	{
		if (i != owner && playeringame[i] && players[i].Bot != nullptr && players[i].Bot->SplitOwner == owner)
			RemoveSplitPlayer(i);
	}
}

//==========================================================================
//
// Online splitscreen: the PC a controller is on owns that player and sends
// its join, per-tic input, weapon switches, mod net events and leave as net
// commands, so every PC plays the same game. The other PCs see it as a
// normal remote player.
// shortcut: no client prediction for these players (they move with network
// latency on their own screen) and SplitOwner is not saved; add both if
// online split players feel laggy or saved online games need them.
//
//==========================================================================

// Called while building the local tic, so the commands ride in it.
void G_WriteSplitscreenCmds()
{
	if (!netgame)
		return;
	for (int i = 0; i < MAXPLAYERS; i++)
	{
		if (!playeringame[i] || players[i].Bot == nullptr || players[i].Bot->LocalPad < 0)
			continue;
		usercmd_t cmd = {};
		G_BuildSplitscreenCmd(players[i].Bot->LocalPad, &players[i], &cmd);
		Net_WriteInt8(DEM_SPLITCMD);
		Net_WriteInt8(i);
		Net_WriteInt32(cmd.buttons);
		Net_WriteInt16(cmd.pitch);
		Net_WriteInt16(cmd.yaw);
		Net_WriteInt16(cmd.roll);
		Net_WriteInt16(cmd.forwardmove);
		Net_WriteInt16(cmd.sidemove);
		Net_WriteInt16(cmd.upmove);
	}
}

// Whether 'sender' may drive player pnum (the commands come from the network).
static bool OwnsSplitPlayer(int sender, int pnum)
{
	return pnum >= 0 && pnum < MAXPLAYERS && playeringame[pnum] && players[pnum].Bot != nullptr
		&& players[pnum].Bot->SplitOwner == sender;
}

void G_SplitNetCommand(int cmd, TArrayView<uint8_t>& stream, int player)
{
	switch (cmd)
	{
	case DEM_SPLITJOIN:
	{
		const int pad = ReadInt8(stream);
		const bool copyinv = ReadInt8(stream) != 0;
		const char* info = ReadStringConst(stream);
		if (pad >= SPLITPAD_MAX)
			break;
		if (player == consoleplayer)
			SplitJoinPending &= ~(1u << pad);
		if (!deathmatch)
			DoAddSplitPlayer(player, pad, copyinv, info);
		break;
	}
	case DEM_SPLITCMD:
	{
		const int pnum = ReadInt8(stream);
		usercmd_t c;
		c.buttons = ReadInt32(stream);
		c.pitch = ReadInt16(stream);
		c.yaw = ReadInt16(stream);
		c.roll = ReadInt16(stream);
		c.forwardmove = ReadInt16(stream);
		c.sidemove = ReadInt16(stream);
		c.upmove = ReadInt16(stream);
		if (OwnsSplitPlayer(player, pnum))
			players[pnum].Bot->NetCmd = c;
		break;
	}
	case DEM_SPLITLEAVE:
	{
		const int pnum = ReadInt8(stream);
		if (OwnsSplitPlayer(player, pnum))
			RemoveSplitPlayer(pnum);
		break;
	}
	case DEM_SPLITWEAPON:
	{
		const int pnum = ReadInt8(stream);
		const int slot = ReadInt8(stream);
		if (OwnsSplitPlayer(player, pnum))
			SelectWeapon(pnum, slot);
		break;
	}
	case DEM_SPLITNETEVENT:
	{
		const int pnum = ReadInt8(stream);
		const char* name = ReadStringConst(stream);
		int arg[3];
		for (int& a : arg)
			a = ReadInt32(stream);
		const bool manual = ReadInt8(stream) != 0;
		if (OwnsSplitPlayer(player, pnum))
			primaryLevel->localEventManager->Console(pnum, name, arg[0], arg[1], arg[2], manual, false);
		break;
	}
	}
}

//==========================================================================
//
// Joining and leaving changes the player list, so it must happen inside the
// game tic. Console commands typed by the user run outside of it, between
// client prediction and its rollback, which would throw the new player away.
// The commands only queue a request; G_Ticker applies it.
//
//==========================================================================

struct FSplitscreenRequest
{
	int pad;
	bool leave;
	bool force;
};
static TArray<FSplitscreenRequest> SplitscreenRequests;

void G_RunSplitscreenRequests()
{
	for (auto& req : SplitscreenRequests)
	{
		if (req.leave)
		{
			if (FindSplitscreenPlayer(req.pad) >= 0)
			{
				G_RemoveSplitscreenPlayer(req.pad);
				Printf("Controller %d left.\n", req.pad + 1);
			}
		}
		else if (G_AddSplitscreenPlayer(req.pad, req.force))
		{
			Printf("Controller %d joined.\n", req.pad + 1);
		}
	}
	SplitscreenRequests.Clear();
}

static void QueueSplitscreenRequest(int pad, bool leave, bool force)
{
	if (pad < 0 || pad >= SPLITPAD_MAX)
	{
		Printf("Controller number must be 1-%d.\n", SPLITPAD_MAX);
		return;
	}
	SplitscreenRequests.Push({ pad, leave, force });
}

CCMD(splitscreen_join)
{
	int pad = -1;
	if (argv.argc() > 1)
	{
		pad = atoi(argv[1]) - 1;
	}
	else
	{
		// First connected controller that is not taken yet.
		for (int i = 0; i < SPLITPAD_MAX && pad < 0; i++)
		{
			FSplitPadState s;
			if (FindSplitscreenPlayer(i) < 0 && I_GetSplitPadState(i, s) && s.connected)
				pad = i;
		}
		if (pad < 0)
		{
			Printf("No free controller found. Usage: splitscreen_join [controller 1-4]\n");
			return;
		}
	}
	QueueSplitscreenRequest(pad, false, false);
}

CCMD(splitscreen_leave)
{
	if (argv.argc() < 2)
	{
		Printf("Usage: splitscreen_leave <controller 1-4>\n");
		return;
	}
	QueueSplitscreenRequest(atoi(argv[1]) - 1, true, false);
}

// Testing aid: adds a splitscreen player on the given controller slot even if
// nothing is connected there (that player just stands still).
CCMD(splitscreen_debugadd)
{
	QueueSplitscreenRequest(argv.argc() > 1 ? atoi(argv[1]) - 1 : 3, false, true);
}

//==========================================================================
//
// Whether a player is currently playing with a controller: splitscreen
// players always are, player 1 is when their last key press came from one.
// This is local input state, so it must not drive game logic in netgames.
//
//==========================================================================

bool G_PlayerUsesGamepad(int pnum)
{
	if (pnum < 0 || pnum >= MAXPLAYERS || !playeringame[pnum])
		return false;
	if (players[pnum].Bot != nullptr)
		return players[pnum].Bot->LocalPad >= 0;
	return pnum == consoleplayer && I_LastInputWasGamepad;
}

DEFINE_ACTION_FUNCTION(_PlayerInfo, UsingGamepad)
{
	PARAM_SELF_STRUCT_PROLOGUE(player_t);
	ACTION_RETURN_BOOL(G_PlayerUsesGamepad(int(self - players)));
}

//==========================================================================
//
// Input prompts: the controller button art for a command, per player.
// Images are graphics/prompts/<style>/<button>.png (Kenney Input Prompts, CC0).
//
//==========================================================================

CVAR(Int, ui_padprompts, 1, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)	// 0 Xbox 360, 1 Xbox One, 2 PS4, 3 PS5, 4 Switch

static const char* PadArtName(int key)
{
	switch (key)
	{
	case KEY_PAD_A: return "a";
	case KEY_PAD_B: return "b";
	case KEY_PAD_X: return "x";
	case KEY_PAD_Y: return "y";
	case KEY_PAD_LSHOULDER: return "lb";
	case KEY_PAD_RSHOULDER: return "rb";
	case KEY_PAD_LTRIGGER: return "lt";
	case KEY_PAD_RTRIGGER: return "rt";
	case KEY_PAD_START: return "start";
	case KEY_PAD_BACK: return "back";
	case KEY_PAD_LTHUMB: return "ls";
	case KEY_PAD_RTHUMB: return "rs";
	case KEY_PAD_DPAD_UP: return "dup";
	case KEY_PAD_DPAD_DOWN: return "ddown";
	case KEY_PAD_DPAD_LEFT: return "dleft";
	case KEY_PAD_DPAD_RIGHT: return "dright";
	default: return nullptr;
	}
}

// Image path for the button this player presses for cmd, "" when they play on keyboard/mouse
// or no controller button is bound (then show the key name instead).
FString G_PromptImage(int pnum, const char* cmd)
{
	if (!G_PlayerUsesGamepad(pnum))
		return "";
	const char* art = nullptr;
	if (players[pnum].Bot != nullptr)
	{
		// extra splitscreen players: fixed layout of G_BuildSplitscreenCmd
		// shortcut: +ability3 (LB + RB together) has no single button, so it falls back to text
		static const char* const fixed[][2] = { { "+use", "y" }, { "+reload", "x" }, { "+jump", "a" }, { "crouch", "b" },
			{ "+crouch", "b" }, { "+attack", "rt" }, { "+altattack", "lt" }, { "+zoom", "rs" }, { "+ability1", "lb" }, { "+ability2", "rb" },
			{ "weapnext", "dright" }, { "weapprev", "dleft" }, { "menu_main", "start" } };
		for (auto& f : fixed)
			if (!stricmp(cmd, f[0])) { art = f[1]; break; }
	}
	else
	{
		for (int key : Bindings.GetKeysForCommand(cmd))
			if ((art = PadArtName(key)) != nullptr) break;
	}
	if (art == nullptr)
		return "";
	static const char* const styles[] = { "xbox360", "xboxone", "ps4", "ps5", "switch" };
	FString path;
	path.Format("graphics/prompts/%s/%s.png", styles[clamp<int>(ui_padprompts, 0, 4)], art);
	return path;
}

// Name of the first keyboard/mouse key bound to cmd, "" if none.
FString G_PromptKeyName(const char* cmd)
{
	for (int key : Bindings.GetKeysForCommand(cmd))
		if (key < KEY_FIRSTJOYBUTTON || key == KEY_MWHEELUP || key == KEY_MWHEELDOWN)	// keyboard + mouse
			return KeyNames[key] ? FString(KeyNames[key]).MakeUpper() : FString();
	return "";
}

DEFINE_ACTION_FUNCTION(_PlayerInfo, PromptImage)
{
	PARAM_SELF_STRUCT_PROLOGUE(player_t);
	PARAM_STRING(cmd);
	ACTION_RETURN_STRING(G_PromptImage(int(self - players), cmd.GetChars()));
}

DEFINE_ACTION_FUNCTION(_PlayerInfo, PromptKeyName)
{
	PARAM_SELF_STRUCT_PROLOGUE(player_t);
	PARAM_STRING(cmd);
	ACTION_RETURN_STRING(G_PromptKeyName(cmd.GetChars()));
}

//==========================================================================
//
// Ticks the own status bar of every extra local player, as that player.
//
//==========================================================================

// Number of local splitscreen players (0 when not in splitscreen), for mods and SBARINFO
// (for example: IfCVarInt not splitscreen_players, 2 { ...singleplayer only... }).
CVAR(Int, splitscreen_players, 0, CVAR_NOSET | CVAR_NOSAVE)

void G_TickSplitStatusBars()
{
	int locals[MAXPLAYERS];
	const int count = G_GetLocalPlayers(locals);
	const int splitcount = count > 1 ? count : 0;
	if (splitscreen_players != splitcount)
	{
		UCVarValue val;
		val.Int = splitcount;
		splitscreen_players->ForceSet(val, CVAR_Int);
	}
	if (StatusBar == nullptr)
		return;
	if (count <= 1)
		return;

	DBaseStatusBar* const mainbar = StatusBar;
	const int cp = consoleplayer;
	for (int i = 0; i < count; i++)
	{
		if (locals[i] == cp)
			continue;
		DBaseStatusBar* sb = ST_GetSplitStatusBar(locals[i], mainbar);
		if (sb == nullptr || sb == mainbar)
			continue;
		StatusBar = sb;
		consoleplayer = locals[i];
		sb->CPlayer = &players[locals[i]];
		sb->CallTick();
		consoleplayer = cp;
		StatusBar = mainbar;
	}
}

//==========================================================================
//
// Loading a save removes every bot. Splitscreen players instead stay in the
// game as plain player slots, so the save's data for them lands on them (by
// name), and get their controller back once the level is loaded.
//
//==========================================================================

static int LoadPads[MAXPLAYERS], LoadOwners[MAXPLAYERS];

void G_DetachSplitPlayersForLoad()
{
	for (int i = 0; i < MAXPLAYERS; i++)
	{
		LoadPads[i] = LoadOwners[i] = -1;
		DBot* bot = playeringame[i] ? players[i].Bot.Get() : nullptr;
		if (bot == nullptr || (bot->LocalPad < 0 && bot->SplitOwner < 0))
			continue;
		LoadPads[i] = bot->LocalPad;
		LoadOwners[i] = bot->SplitOwner;
		bot->Destroy();
		players[i].Bot = nullptr;
	}
}

void G_ReattachSplitPlayersAfterLoad()
{
	for (int i = 0; i < MAXPLAYERS; i++)
	{
		if (LoadPads[i] < 0 && LoadOwners[i] < 0)
			continue;
		if (!playeringame[i])
		{
			if (LoadPads[i] >= 0)
				I_SplitscreenReservedPads &= ~(1u << LoadPads[i]);
		}
		else
		{
			// The save normally brings this player's bot thinker back; make one if it did not.
			if (players[i].Bot == nullptr && primaryLevel != nullptr)
			{
				players[i].Bot = primaryLevel->CreateThinker<DBot>();
				players[i].Bot->player = &players[i];
			}
			if (players[i].Bot != nullptr)
			{
				players[i].Bot->LocalPad = LoadPads[i];
				players[i].Bot->SplitOwner = LoadOwners[i];
			}
		}
		LoadPads[i] = LoadOwners[i] = -1;
	}
}
