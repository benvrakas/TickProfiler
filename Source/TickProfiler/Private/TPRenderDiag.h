// Render-side load from factory buildings in a rendering game: lightweight (abstract) instances added and removed,
// instanced-mesh scene proxies created (a proxy is rebuilt whole, with every instance of its component), conveyor item
// uploads, frozen conveyor items, and actors spawned and destroyed. Written to render.csv (per second),
// render_detail.csv (per class window) and render_census.jsonl (per class window). Rendering game only, level 2+.
#pragma once

#include "CoreMinimal.h"

class UWorld;

namespace TickProfiler::RenderDiag
{
	/** CSV headers of render.csv and render_detail.csv. */
	void SetHeaders();

	/** Installs the hooks. ShouldInstall decides each by name (-TickProfilerSkipHooks); NoteInstalled records it. */
	void InstallHooks(TFunctionRef<bool(const TCHAR*)> ShouldInstall, TFunctionRef<void(const TCHAR*)> NoteInstalled);

	/** Game thread, once per second: one render.csv line, and a mark when a watched console variable changed. */
	void EmitSecond(UWorld* World, int32 Frames);

	/** Game thread, once per class window: render_detail.csv rows and one render_census.jsonl line. */
	void EmitWindow(UWorld* World, double WindowSeconds);
}
