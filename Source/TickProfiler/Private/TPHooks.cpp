#include "TPHooks.h"

#include "Buildables/FGBuildable.h"
#include "Containers/Ticker.h"
#include "TickTaskManagerInterface.h"
#include "Components/ActorComponent.h"
#include "Engine/ActorChannel.h"
#include "Engine/Engine.h"
#include "Engine/GameEngine.h"
#include "Engine/LatentActionManager.h"
#include "Engine/NetDriver.h"
#include "Engine/World.h"
#include "FGBuildableSubsystem.h"
#include "FGSaveSession.h"
#include "TPRenderDiag.h"
#include "GameFramework/Actor.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Net/DataBunch.h"
#include "Framework/Application/SlateApplication.h"
#include "Patching/NativeHookManager.h"
#include "RenderingThread.h"
#include "TPClient.h"
#include "UObject/UObjectGlobals.h"
#include "Tickable.h"
#include "TimerManager.h"
#include "TPCollector.h"
#include "TPCore.h"

using namespace TickProfiler;

TSet<FString> FTickProfilerHooks::Skip;
bool FTickProfilerHooks::bSkipAll = false;
bool FTickProfilerHooks::bNetHooksInstalled = false;
FDelegateHandle FTickProfilerHooks::NetHookHandle;

namespace
{
	/** Logs before installing, so a fatal hook failure names the hook that caused it. */
	void Announce(const TCHAR* Name)
	{
		UE_LOG(LogTickProfiler, Display, TEXT("Installing hook %s (skip it with -TickProfilerSkipHooks=%s if it fails)"), Name, Name);
	}

	/** Receive calls running on this thread: only the outermost is timed, so a nested one is not counted twice. */
	thread_local int32 GNetReceiveDepth = 0;

	/**
	 * Times one receive call on an actor channel and records it for the channel's actor, counting it as a new actor if
	 * the call spawned one. A channel that has no actor before the call is opening, but opening does not always spawn:
	 * it finds an actor placed in the level, or one that went dormant and is waking up (common for buildables). An actor
	 * spawned in this frame has an age of 0, because CreationTime is the world time at spawn and world time only moves
	 * between frames.
	 */
	template <typename TCall>
	void TimeNetReceive(const UActorChannel* Channel, TCall&& Call)
	{
		if (GetLevel() < 2 || GNetReceiveDepth > 0)
		{
			Call();
			return;
		}
		const AActor* Before = Channel->Actor;
		++GNetReceiveDepth;
		const uint64 Start = FPlatformTime::Cycles64();
		Call();
		const uint64 Cycles = FPlatformTime::Cycles64() - Start;
		--GNetReceiveDepth;
		const AActor* After = Channel->Actor;
		// A close bunch can clear the channel's actor; the time then belongs to the actor it had. Garbage collection does
		// not run inside the call, so that actor is still in memory even if it was destroyed.
		if (const AActor* Target = After ? After : Before)
		{
			const bool bSpawned = Before == nullptr && After != nullptr && After->GetGameTimeSinceCreation() <= 0.0f;
			RecordObject(EObjKind::NetReceive, Target, Cycles, bSpawned ? 1 : 0);
		}
	}

	EPhase TickGroupPhase(const ETickingGroup Group)
	{
		// UWorld::Tick only runs TG_PrePhysics..TG_LastDemotable; newly spawned ticks run inside those groups.
		const int32 Index = static_cast<int32>(EPhase::TG_PrePhysics) + static_cast<int32>(Group);
		return Index <= static_cast<int32>(EPhase::TG_LastDemotable) ? static_cast<EPhase>(Index) : EPhase::TG_LastDemotable;
	}
}

bool FTickProfilerHooks::ShouldInstall(const TCHAR* Name)
{
	if (bSkipAll || Skip.Contains(Name))
	{
		FCollector::Get().NoteHook(Name, false, TEXT("skipped by -TickProfilerSkipHooks"));
		return false;
	}
	Announce(Name);
	return true;
}

void FTickProfilerHooks::Install()
{
	FString SkipList;
	if (FParse::Value(FCommandLine::Get(), TEXT("TickProfilerSkipHooks="), SkipList, false))
	{
		TArray<FString> Names;
		SkipList.ParseIntoArray(Names, TEXT(","));
		for (FString& Name : Names)
		{
			Name.TrimStartAndEndInline();
			bSkipAll |= Name.Equals(TEXT("All"), ESearchCase::IgnoreCase);
			Skip.Add(Name);
		}
	}

	if (ShouldInstall(TEXT("WorldTick")))
	{
		SUBSCRIBE_METHOD(UWorld::Tick, [](auto& Scope, UWorld* Self, ELevelTick TickType, float DeltaSeconds)
		{
			if (Self && Self->IsGameWorld())
			{
				FPhaseScope Phase(EPhase::WorldTick);
				Scope(Self, TickType, DeltaSeconds);
			}
		});
		FCollector::Get().NoteHook(TEXT("WorldTick"), true);
	}

	if (ShouldInstall(TEXT("TickGroups")))
	{
		// Not UWorld::RunTickGroup: it is defined next to UWorld::Tick and inlined into it in the shipped build, so a hook
		// on its exported copy never fires (seen on the Windows server). The tick task manager's RunTickGroup is virtual
		// and always called through the vtable; it is resolved through the live manager. Only game worlds tick groups
		// on a dedicated server or in a game, so no world filter is needed.
		SUBSCRIBE_METHOD_VIRTUAL(FTickTaskManagerInterface::RunTickGroup, &FTickTaskManagerInterface::Get(),
			[](auto& Scope, FTickTaskManagerInterface* Self, ETickingGroup Group, bool bBlockTillComplete)
			{
				FPhaseScope Phase(TickGroupPhase(Group));
				Scope(Self, Group, bBlockTillComplete);
			});
		FCollector::Get().NoteHook(TEXT("TickGroups"), true);
	}

	if (ShouldInstall(TEXT("ActorTick")))
	{
		// Virtual: resolved through the vtable of a real FActorTickFunction (the AActor default object's).
		SUBSCRIBE_METHOD_VIRTUAL(FActorTickFunction::ExecuteTick, &GetMutableDefault<AActor>()->PrimaryActorTick,
			[](auto& Scope, FActorTickFunction* Self, float DeltaTime, ELevelTick TickType, ENamedThreads::Type CurrentThread, const FGraphEventRef& CompletionEvent)
			{
				AActor* Target = Self->Target;
				if (GetLevel() < 2 || !Target)
				{
					return; // forwarded untimed
				}
				const uint64 Start = FPlatformTime::Cycles64();
				Scope(Self, DeltaTime, TickType, CurrentThread, CompletionEvent);
				RecordObject(EObjKind::ActorTick, Target, FPlatformTime::Cycles64() - Start);
			});
		FCollector::Get().NoteHook(TEXT("ActorTick"), true);
	}

	if (ShouldInstall(TEXT("ComponentTick")))
	{
		SUBSCRIBE_METHOD_VIRTUAL(FActorComponentTickFunction::ExecuteTick, &GetMutableDefault<UActorComponent>()->PrimaryComponentTick,
			[](auto& Scope, FActorComponentTickFunction* Self, float DeltaTime, ELevelTick TickType, ENamedThreads::Type CurrentThread, const FGraphEventRef& CompletionEvent)
			{
				UActorComponent* Target = Self->Target;
				if (GetLevel() < 2 || !Target)
				{
					return;
				}
				const uint64 Start = FPlatformTime::Cycles64();
				Scope(Self, DeltaTime, TickType, CurrentThread, CompletionEvent);
				RecordObject(EObjKind::ComponentTick, Target, FPlatformTime::Cycles64() - Start);
			});
		FCollector::Get().NoteHook(TEXT("ComponentTick"), true);
	}

	if (ShouldInstall(TEXT("FactoryTick")))
	{
		SUBSCRIBE_METHOD(AFGBuildableSubsystem::TickFactory, [](auto& Scope, AFGBuildableSubsystem* Self, float DeltaTime, ELevelTick TickType)
		{
			FPhaseScope Phase(EPhase::FactoryTick);
			Scope(Self, DeltaTime, TickType);
		});
		FCollector::Get().NoteHook(TEXT("FactoryTick"), true);
	}

	if (ShouldInstall(TEXT("Timers")))
	{
		SUBSCRIBE_METHOD(FTimerManager::Tick, [](auto& Scope, FTimerManager* Self, float DeltaTime)
		{
			FPhaseScope Phase(EPhase::TimerManager);
			Scope(Self, DeltaTime);
		});
		FCollector::Get().NoteHook(TEXT("Timers"), true);
	}

	if (ShouldInstall(TEXT("Tickables")))
	{
		SUBSCRIBE_METHOD(FTickableGameObject::TickObjects, [](auto& Scope, UWorld* World, ELevelTick TickType, bool bIsPaused, float DeltaSeconds)
		{
			FPhaseScope Phase(EPhase::TickableObjects);
			Scope(World, TickType, bIsPaused, DeltaSeconds);
		});
		FCollector::Get().NoteHook(TEXT("Tickables"), true);
	}

	if (ShouldInstall(TEXT("Latent")))
	{
		SUBSCRIBE_METHOD(FLatentActionManager::ProcessLatentActions, [](auto& Scope, FLatentActionManager* Self, UObject* InObject, float DeltaTime)
		{
			// Per-object calls happen inside actor ticks and are already counted there; time only the world-wide flush.
			if (InObject == nullptr)
			{
				FPhaseScope Phase(EPhase::LatentActions);
				Scope(Self, InObject, DeltaTime);
			}
		});
		FCollector::Get().NoteHook(TEXT("Latent"), true);
	}

	if (ShouldInstall(TEXT("Streaming")))
	{
		SUBSCRIBE_METHOD(UWorld::UpdateLevelStreaming, [](auto& Scope, UWorld* Self, const TOptional<const UE::FTimeout>& Timeout)
		{
			FPhaseScope Phase(EPhase::LevelStreaming);
			Scope(Self, Timeout);
		});
		FCollector::Get().NoteHook(TEXT("Streaming"), true);
	}

	if (ShouldInstall(TEXT("EndOfFrame")))
	{
		SUBSCRIBE_METHOD(UWorld::SendAllEndOfFrameUpdates, [](auto& Scope, UWorld* Self)
		{
			FPhaseScope Phase(EPhase::EndOfFrameUpdates);
			Scope(Self);
		});
		FCollector::Get().NoteHook(TEXT("EndOfFrame"), true);
	}

	if (ShouldInstall(TEXT("GC")))
	{
		SUBSCRIBE_METHOD(UEngine::ConditionalCollectGarbage, [](auto& Scope, UEngine* Self)
		{
			FPhaseScope Phase(EPhase::GarbageCollect);
			Scope(Self);
		});
		FCollector::Get().NoteHook(TEXT("GC"), true);
	}

	if (ShouldInstall(TEXT("Save")))
	{
		SUBSCRIBE_METHOD(UFGSaveSession::SaveWorldImplementation, [](auto& Scope, UFGSaveSession* Self, FString GameName)
		{
			FPhaseScope Phase(EPhase::SaveWorld);
			const uint64 Start = FPlatformTime::Cycles64();
			Scope(Self, GameName);
			UE_LOG(LogTickProfiler, Display, TEXT("Save took %.0f ms on the game thread"), CyclesToMs(FPlatformTime::Cycles64() - Start));
		});
		FCollector::Get().NoteHook(TEXT("Save"), true);
	}

	if (ShouldInstall(TEXT("CoreTicker")))
	{
		// Runs once per frame outside the world tick: HTTP (including the dedicated server's HTTPS API and the console
		// commands it runs), online services and other engine tickers. Other FTSTicker instances are not timed.
		SUBSCRIBE_METHOD(FTSTicker::Tick, [](auto& Scope, FTSTicker* Self, float DeltaTime)
		{
			if (Self == &FTSTicker::GetCoreTicker() && IsInGameThread())
			{
				FPhaseScope Phase(EPhase::CoreTicker);
				Scope(Self, DeltaTime);
			}
		});
		FCollector::Get().NoteHook(TEXT("CoreTicker"), true);
	}

	if (ShouldInstall(TEXT("ReplicateActor")))
	{
		SUBSCRIBE_METHOD(UActorChannel::ReplicateActor, [](auto& Scope, UActorChannel* Self)
		{
			AActor* Actor = Self->Actor;
			if (GetLevel() < 2 || !Actor)
			{
				return;
			}
			const uint64 Start = FPlatformTime::Cycles64();
			const int64 Bits = Scope(Self);
			RecordObject(EObjKind::Replication, Actor, FPlatformTime::Cycles64() - Start, Bits > 0 ? static_cast<uint64>(Bits) : 0);
		});
		FCollector::Get().NoteHook(TEXT("ReplicateActor"), true);
	}

	if (ShouldInstall(TEXT("NetReceive")))
	{
		// A received bunch is processed in ReceivedBunch, or queued while objects it refers to load and processed later
		// in ProcessQueuedBunches (called from the channel's tick and from UNetConnection::Tick). Both call
		// ProcessBunchInternal directly in the shipped build; the exported ProcessBunch wrapper is on neither path.
		SUBSCRIBE_METHOD_VIRTUAL(UActorChannel::ReceivedBunch, GetMutableDefault<UActorChannel>(), [](auto& Scope, UActorChannel* Self, FInBunch& Bunch)
		{
			TimeNetReceive(Self, [&] { Scope(Self, Bunch); });
		});
		SUBSCRIBE_METHOD(UActorChannel::ProcessQueuedBunches, [](auto& Scope, UActorChannel* Self)
		{
			// Called every tick for channels waiting on objects; with nothing queued it only checks pending GUIDs.
			if (Self->QueuedBunches.Num() == 0)
			{
				return; // forwarded untimed
			}
			TimeNetReceive(Self, [&] { Scope(Self); });
		});
		FCollector::Get().NoteHook(TEXT("NetReceive"), true);
	}

	InstallClientHooks();

	// The net driver's functions are virtual and the concrete class (IpNetDriver, SteamSockets, ...) is only known once
	// a world has one, so these hooks are installed from the first world tick that has a net driver. That runs on the
	// game thread before the world's own net dispatch, so the functions are not executing while they are patched.
	if (!bSkipAll && !Skip.Contains(TEXT("Net")))
	{
		NetHookHandle = FWorldDelegates::OnWorldTickStart.AddStatic(&FTickProfilerHooks::InstallNetHooks);
	}
	else
	{
		FCollector::Get().NoteHook(TEXT("Net"), false, TEXT("skipped by -TickProfilerSkipHooks"));
	}
}

void FTickProfilerHooks::InstallClientHooks()
{
	// Frame stages outside the world tick that only a rendering game has. On a dedicated server these are not
	// installed, so the server's cost and data stay as they were.
	if (!Client::IsActive())
	{
		return;
	}
	if (ShouldInstall(TEXT("RenderWait")))
	{
		// UnrealEngine.h still declares a deprecated Sync(bool), so the overload is named explicitly.
		SUBSCRIBE_METHOD_EXPLICIT(void(*)(FFrameEndSync::EFlushMode), FFrameEndSync::Sync, [](auto& Scope, FFrameEndSync::EFlushMode Mode)
		{
			// Only the end-of-frame wait. FlushRenderingCommands also calls Sync (EFlushMode::Threads); that wait is timed
			// as render_flush, and counting it here too made "waiting for the render side" include every flush.
			if (IsInGameThread() && Mode == FFrameEndSync::EFlushMode::EndFrame)
			{
				FPhaseScope Phase(EPhase::RenderWait);
				Scope(Mode);
			}
		});
		FCollector::Get().NoteHook(TEXT("RenderWait"), true);
	}
	if (ShouldInstall(TEXT("Slate")))
	{
		SUBSCRIBE_METHOD_EXPLICIT(void(FSlateApplication::*)(ESlateTickType), FSlateApplication::Tick, [](auto& Scope, FSlateApplication* Self, ESlateTickType TickType)
		{
			if (IsInGameThread())
			{
				FPhaseScope Phase(EPhase::Slate);
				Scope(Self, TickType);
			}
		});
		FCollector::Get().NoteHook(TEXT("Slate"), true);
	}
	if (ShouldInstall(TEXT("Viewport")))
	{
		SUBSCRIBE_METHOD_VIRTUAL(UGameEngine::RedrawViewports, GetMutableDefault<UGameEngine>(), [](auto& Scope, UGameEngine* Self, bool bShouldPresent)
		{
			FPhaseScope Phase(EPhase::ViewportDraw);
			Scope(Self, bShouldPresent);
		});
		FCollector::Get().NoteHook(TEXT("Viewport"), true);
	}
	if (ShouldInstall(TEXT("BlockingLoad")))
	{
		// Both overloads; one may call the other, and the phase only times the outermost call on a thread.
		SUBSCRIBE_METHOD_EXPLICIT(void(*)(int32), FlushAsyncLoading, [](auto& Scope, int32 RequestId)
		{
			if (IsInGameThread())
			{
				FPhaseScope Phase(EPhase::BlockingLoad);
				Scope(RequestId);
			}
		});
		SUBSCRIBE_METHOD_EXPLICIT(void(*)(TConstArrayView<int32>), FlushAsyncLoading, [](auto& Scope, TConstArrayView<int32> RequestIds)
		{
			if (IsInGameThread())
			{
				FPhaseScope Phase(EPhase::BlockingLoad);
				Scope(RequestIds);
			}
		});
		FCollector::Get().NoteHook(TEXT("BlockingLoad"), true);
	}
	if (ShouldInstall(TEXT("RenderFlush")))
	{
		// Engine delegates around FlushRenderingCommands (game thread only), not a patch.
		static TOptional<FPhaseScope> FlushScope;
		static int32 FlushDepth = 0;
		FCoreRenderDelegates::OnFlushRenderingCommandsStart.AddLambda([]()
		{
			if (IsInGameThread() && FlushDepth++ == 0)
			{
				FlushScope.Emplace(EPhase::RenderFlush);
			}
		});
		FCoreRenderDelegates::OnFlushRenderingCommandsEnd.AddLambda([]()
		{
			if (IsInGameThread() && FlushDepth > 0 && --FlushDepth == 0)
			{
				FlushScope.Reset();
			}
		});
		FCollector::Get().NoteHook(TEXT("RenderFlush"), true, TEXT("engine delegates"));
	}
	// Render-side load from buildings: lightweight instance changes, instanced-mesh proxy rebuilds, conveyor items.
	TickProfiler::RenderDiag::InstallHooks([](const TCHAR* Name) { return ShouldInstall(Name); },
		[](const TCHAR* Name) { FCollector::Get().NoteHook(Name, true); });
}

void FTickProfilerHooks::InstallNetHooks(UWorld* World, ELevelTick, float)
{
	if (bNetHooksInstalled || !World || !World->IsGameWorld())
	{
		return;
	}
	UNetDriver* Driver = World->GetNetDriver();
	if (!Driver)
	{
		return;
	}
	bNetHooksInstalled = true;
	FWorldDelegates::OnWorldTickStart.Remove(NetHookHandle);
	const FString DriverClass = Driver->GetClass()->GetName();
	Announce(TEXT("Net"));

	SUBSCRIBE_METHOD_VIRTUAL(UNetDriver::TickDispatch, Driver, [](auto& Scope, UNetDriver* Self, float DeltaTime)
	{
		FPhaseScope Phase(EPhase::NetTickDispatch);
		Scope(Self, DeltaTime);
	});
	SUBSCRIBE_METHOD_VIRTUAL(UNetDriver::TickFlush, Driver, [](auto& Scope, UNetDriver* Self, float DeltaSeconds)
	{
		FPhaseScope Phase(EPhase::NetTickFlush);
		Scope(Self, DeltaSeconds);
	});
	SUBSCRIBE_METHOD_VIRTUAL(UNetDriver::ServerReplicateActors, Driver, [](auto& Scope, UNetDriver* Self, float DeltaSeconds)
	{
		FPhaseScope Phase(EPhase::NetReplicateActors);
		Scope(Self, DeltaSeconds);
	});
	FCollector::Get().NoteHook(TEXT("Net"), true, FString::Printf(TEXT("for %s; other net driver classes are not timed"), *DriverClass));
}
