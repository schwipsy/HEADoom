/*
** hw_clock.cpp
**
** Hardware render profiling info
**
**---------------------------------------------------------------------------
**
** Copyright 2007-2018 Christoph Oelckers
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


#include <algorithm>
#include "c_console.h"
#include "c_dispatch.h"
#include "v_video.h"
#include "hw_clock.h"
#include "i_time.h"
#include "i_interface.h"
#include "printf.h"

glcycle_t RenderWall,SetupWall,ClipWall;
glcycle_t RenderFlat,SetupFlat;
glcycle_t RenderSprite,SetupSprite;
glcycle_t All, Finish, PortalAll, Bsp;
glcycle_t ProcessAll, PostProcess;
glcycle_t RenderAll;
glcycle_t Dirty;
glcycle_t drawcalls;
glcycle_t twoD, Flush3D;
glcycle_t MTWait, WTTotal;
int vertexcount, flatvertices, flatprimitives;

int rendered_lines,rendered_flats,rendered_sprites,render_vertexsplit,render_texsplit,rendered_decals, rendered_portals, rendered_commandbuffers;
int hc_glow_draws, hc_fx_sprites, hc_fx_draws;	// HEADoom: draw calls for fake-light wall glows (hw_decal.cpp), shown by bench
int iter_dlightf, iter_dlight, draw_dlight, draw_dlightf;
int lstat_uploads, lstat_lights, lstat_indexchanges, lstat_dyn_uploads, lstat_dyn_lights, lstat_dyn_indexchanges, lstat_full, lstat_dyn_full, lstat_bufused, lstat_bufsize, lstat_lightsall, lstat_lightsactive;

void ResetProfilingData()
{
	All.Reset();
	All.Clock();
	Bsp.Reset();
	PortalAll.Reset();
	RenderAll.Reset();
	ProcessAll.Reset();
	PostProcess.Reset();
	RenderWall.Reset();
	SetupWall.Reset();
	ClipWall.Reset();
	RenderFlat.Reset();
	SetupFlat.Reset();
	RenderSprite.Reset();
	SetupSprite.Reset();
	drawcalls.Reset();
	MTWait.Reset();
	WTTotal.Reset();

	flatvertices=flatprimitives=vertexcount=0;
	render_texsplit=render_vertexsplit=rendered_lines=rendered_flats=rendered_sprites=rendered_decals=rendered_portals = 0;
	hc_glow_draws = hc_fx_sprites = hc_fx_draws = 0;
}

//-----------------------------------------------------------------------------
//
// Rendering statistics
//
//-----------------------------------------------------------------------------

static void AppendRenderTimes(FString &str)
{
	double setupwall = SetupWall.TimeMS();
	double clipwall = ClipWall.TimeMS();
	double bsp = Bsp.TimeMS() - ClipWall.TimeMS();

	str.AppendFormat("BSP = %2.3f, Clip=%2.3f\n"
		"W: Render=%2.3f, Setup=%2.3f\n"
		"F: Render=%2.3f, Setup=%2.3f\n"
		"S: Render=%2.3f, Setup=%2.3f\n"
		"2D: %2.3f Finish3D: %2.3f\n"
		"Main thread total=%2.3f, Main thread waiting=%2.3f Worker thread total=%2.3f, Worker thread waiting=%2.3f\n"
		"All=%2.3f, Render=%2.3f, Setup=%2.3f, Portal=%2.3f, Drawcalls=%2.3f, Postprocess=%2.3f, Finish=%2.3f\n",
		bsp, clipwall,
		RenderWall.TimeMS(), setupwall,
		RenderFlat.TimeMS(), SetupFlat.TimeMS(),
		RenderSprite.TimeMS(), SetupSprite.TimeMS(),
		twoD.TimeMS(), Flush3D.TimeMS() - twoD.TimeMS(),
		MTWait.TimeMS() + Bsp.TimeMS(), MTWait.TimeMS(), WTTotal.TimeMS(), WTTotal.TimeMS() - setupwall - SetupFlat.TimeMS() - SetupSprite.TimeMS(),
		All.TimeMS() + Finish.TimeMS(), RenderAll.TimeMS(),	ProcessAll.TimeMS(), PortalAll.TimeMS(), drawcalls.TimeMS(), PostProcess.TimeMS(), Finish.TimeMS());
}

static void AppendRenderStats(FString &out)
{
	out.AppendFormat("Walls: %d (%d splits, %d t-splits, %d vertices)\n"
		"Flats: %d (%d primitives, %d vertices)\n"
		"Sprites: %d, Decals=%d (wall glow draws %d), Batched effects: %d in %d draws, Portals: %d, Command buffers: %d\n",
		rendered_lines, render_vertexsplit, render_texsplit, vertexcount, rendered_flats, flatprimitives, flatvertices, rendered_sprites,rendered_decals, hc_glow_draws, hc_fx_sprites, hc_fx_draws, rendered_portals, rendered_commandbuffers );
}

static void AppendLightStats(FString &out)
{
	out.AppendFormat("DLight - Walls: %d processed, %d rendered - Flats: %d processed, %d rendered\n",
		iter_dlight, draw_dlight, iter_dlightf, draw_dlightf );
	out.AppendFormat("Light lists uploaded: %d (%d lights in them, %.1f per list), light-index changes while drawing: %d\n",
		lstat_dyn_uploads, lstat_dyn_lights, lstat_dyn_uploads ? (double)lstat_dyn_lights / lstat_dyn_uploads : 0., lstat_dyn_indexchanges);
	out.AppendFormat("Dynamic lights: %d in level, %d active; light buffer %d / %d used, uploads that did not fit: %d\n", lstat_lightsall, lstat_lightsactive, lstat_bufused, lstat_bufsize, lstat_dyn_full);
}

ADD_STAT_ONOFF(rendertimes)
{
	static FString buff;
	static int64_t lasttime=0;
	int64_t t=I_msTime();
	if (t-lasttime>1000)
	{
		buff.Truncate(0);
		AppendRenderTimes(buff);
		lasttime=t;
	}
	return buff;
}

STAT_ON(rendertimes)
{
	doBench++;
}

STAT_OFF(rendertimes)
{
	doBench--;
}

ADD_STAT(renderstats)
{
	FString out;
	AppendRenderStats(out);
	return out;
}

ADD_STAT(lightstats)
{
	FString out;
	AppendLightStats(out);
	return out;
}

static int printstats;
static bool switchfps;
static uint64_t waitstart;
EXTERN_CVAR(Bool, vid_fps)

//==========================================================================
//
// benchfps <seconds> [label]: average frame rate over a stretch of play,
// appended to fpsbench.txt (average fps, 1% low fps, average frame time).
// Used to compare graphics settings.
//
//==========================================================================

static uint64_t fpsBenchStart, fpsBenchLast, fpsBenchLength;
static TArray<float> fpsBenchFrames;
static FString fpsBenchLabel;

static void CheckFpsBench()
{
	if (fpsBenchLength == 0)
		return;
	const uint64_t now = I_nsTime();
	if (fpsBenchLast != 0)
		fpsBenchFrames.Push((now - fpsBenchLast) / 1e6f);
	fpsBenchLast = now;
	if (now - fpsBenchStart < fpsBenchLength || fpsBenchFrames.Size() < 2)
		return;

	double total = 0;
	for (float ms : fpsBenchFrames) total += ms;
	TArray<float> sorted = fpsBenchFrames;
	std::sort(sorted.begin(), sorted.end());
	// 1% low: average of the slowest 1% of frames
	const unsigned count = max(1u, sorted.Size() / 100);
	double slow = 0;
	for (unsigned i = 0; i < count; i++) slow += sorted[sorted.Size() - 1 - i];
	slow /= count;

	const double avgms = total / fpsBenchFrames.Size();
	FString line;
	line.Format("%s\tavg %.1f fps\t1%% low %.1f fps\t%.2f ms\t%u frames\n", fpsBenchLabel.GetChars(), 1000.0 / avgms, 1000.0 / slow, avgms, fpsBenchFrames.Size());
	Printf("%s", line.GetChars());
	FILE *f = fopen("fpsbench.txt", "at");
	if (f != nullptr)
	{
		fputs(line.GetChars(), f);
		fclose(f);
	}
	fpsBenchLength = 0;
	fpsBenchFrames.Clear();
}

CCMD(benchfps)
{
	const double seconds = argv.argc() > 1 ? atof(argv[1]) : 10.0;
	fpsBenchLabel = argv.argc() > 2 ? argv[2] : "bench";
	fpsBenchFrames.Clear();
	fpsBenchStart = I_nsTime();
	fpsBenchLast = 0;
	fpsBenchLength = (uint64_t)(max(1.0, seconds) * 1e9);
}

void CheckBench()
{
	CheckFpsBench();
	if (printstats && ConsoleState == c_up)
	{
		// if we started the FPS counter ourselves or ran from the console
		// we need to wait for it to stabilize before using it.
		if (waitstart > 0 && I_msTime() - waitstart < 5000) return;

		FString compose;

		if (sysCallbacks.GetLocationDescription) compose = sysCallbacks.GetLocationDescription();

		AppendRenderStats(compose);
		AppendRenderTimes(compose);
		AppendLightStats(compose);
		compose << "\n\n\n";

		FILE *f = fopen("benchmarks.txt", "at");
		if (f != NULL)
		{
			fputs(compose.GetChars(), f);
			fclose(f);
		}
		Printf("Benchmark info saved\n");
		if (switchfps) vid_fps = false;
		printstats = false;
	}
}

CCMD(bench)
{
	printstats = true;
	if (vid_fps == 0)
	{
		vid_fps = 1;
		waitstart = I_msTime();
		switchfps = true;
	}
	else
	{
		if (ConsoleState == c_up) waitstart = I_msTime();
		switchfps = false;
	}
	C_HideConsole ();
}

bool glcycle_t::active = false;

int doBench = 0;

void  checkBenchActive()
{
	glcycle_t::active = (doBench || printstats);
}
