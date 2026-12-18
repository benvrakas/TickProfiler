#include "TPRenderDiag.h"

#include "AbstractInstanceManager.h"
#include "Buildables/FGBuildable.h"
#include "Buildables/FGBuildableConveyorBase.h"
#include "Components/HierarchicalInstancedStaticMeshComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "FGConveyorInstanceMeshBucket.h"
#include "HAL/IConsoleManager.h"
#include "InstanceData.h"
#include "Misc/ScopeLock.h"
#include "Patching/NativeHookManager.h"
#include "TPCollector.h"
#include "TPCore.h"
#include "TPOutput.h"
#include "UObject/UObjectIterator.h"

namespace TickProfiler::RenderDiag
{
	namespace
	{
		/** What an instanced mesh component draws. */
		enum class ECategory : uint8
		{
			/** Lightweight (abstract) instances: belts, lifts, pipes, foundations and other buildings drawn in batches. */
			Lightweight,
			/** Items on conveyors that have stopped moving, drawn by the conveyor itself. */
			Frozen,
			/** The conveyor item renderer's per-item-type buckets. */
			ItemBucket,
			Other,
			Count
		};
		constexpr int32 NumCategories = static_cast<int32>(ECategory::Count);

		const TCHAR* CategoryName(const ECategory Category)
		{
			switch (Category)
			{
			case ECategory::Lightweight: return TEXT("lightweight");
			case ECategory::Frozen: return TEXT("frozen");
			case ECategory::ItemBucket: return TEXT("item_bucket");
			default: return TEXT("other");
			}
		}

		ECategory CategoryOf(const UInstancedStaticMeshComponent* Component)
		{
			if (Component->IsA<ULightweightHierarchicalInstancedStaticMeshComponent>())
			{
				return ECategory::Lightweight;
			}
			if (Component->IsA<UFGConveyorInstanceMeshBucket>())
			{
				return ECategory::ItemBucket;
			}
			const AActor* Owner = Component->GetOwner();
			return Owner && Owner->IsA<AFGBuildableConveyorBase>() ? ECategory::Frozen : ECategory::Other;
		}

		FString MeshName(const UStaticMeshComponent* Component)
		{
			const UStaticMesh* Mesh = Component ? Component->GetStaticMesh() : nullptr;
			return Mesh ? Mesh->GetName() : FString(TEXT("?"));
		}

		struct FMeshStat
		{
			uint32 Proxies = 0;
			uint64 Instances = 0;
			double Ms = 0.0;
			int32 MaxInstances = 0;
			uint32 Adds = 0;
			uint32 Removes = 0;
		};

		struct FSecond
		{
			uint32 Adds = 0;
			uint32 Removes = 0;
			uint32 Proxies[NumCategories] = {};
			uint64 ProxyInstances[NumCategories] = {};
			double ProxyMs[NumCategories] = {};
			int32 ProxyMaxInstances[NumCategories] = {};
			uint32 ItemUploads = 0;
			uint64 ItemInstances = 0;
			double ItemUploadMs = 0.0;
			uint32 Spawned = 0;
			uint32 Destroyed = 0;
			uint32 BuildablesSpawned = 0;
			uint32 BuildablesDestroyed = 0;
		};

		struct FClassCount
		{
			FString Name;
			uint32 Spawned = 0;
			uint32 Destroyed = 0;
		};

		/** Proxies may be created on worker threads (parallel render state creation), so everything is under one lock. */
		FCriticalSection Lock;
		FSecond Second;
		/** Per category and mesh, for the current class window. */
		TMap<FString, FMeshStat> WindowMeshes[NumCategories];
		TMap<FObjectKey, FClassCount> WindowClasses;

		/** Nested proxy creation (a HISM falling back to its ISM base) is counted once, by the outermost call. */
		thread_local int32 GProxyDepth = 0;

		TWeakObjectPtr<UWorld> HandlerWorld;
		FDelegateHandle SpawnedHandle;
		FDelegateHandle DestroyedHandle;
		FString LastCVars;

		const TCHAR* const WatchedCVars[] = {
			TEXT("FG.MaxInstancesPerLightweightComponent"),
			TEXT("CSS.Conveyor.MaxDrawDistance"),
			TEXT("CSS.Conveyor.AllowConveyorItemFreeze"),
			TEXT("CSS.Conveyor.EnableLodOptimizations"),
			TEXT("CSS.Conveyor.pause"),
			TEXT("CSS.Conveyor.Frequency"),
			TEXT("r.conveyor.itemsShadow"),
			TEXT("r.conveyor.shadow"),
			TEXT("FG.ConveyorChain.CullDistanceScalar"),
			TEXT("r.ViewDistanceScale"),
			TEXT("sg.ViewDistanceQuality"),
			TEXT("sg.ShadowQuality"),
		};

		FString ReadCVars(const TCHAR* Separator, const bool bJson)
		{
			TArray<FString> Parts;
			for (const TCHAR* Name : WatchedCVars)
			{
				const IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(Name);
				const FString Value = Variable ? Variable->GetString() : FString(TEXT("n/a"));
				Parts.Add(bJson ? FString::Printf(TEXT("\"%s\":\"%s\""), Name, *Value) : FString::Printf(TEXT("%s %s"), Name, *Value));
			}
			return FString::Join(Parts, Separator);
		}

		FString CsvField(const FString& Value)
		{
			return Value.Contains(TEXT(",")) || Value.Contains(TEXT("\"")) ? TEXT("\"") + Value.Replace(TEXT("\""), TEXT("\"\"")) + TEXT("\"") : Value;
		}

		void RecordProxy(UInstancedStaticMeshComponent* Component, const uint64 Cycles)
		{
			const ECategory Category = CategoryOf(Component);
			const int32 Index = static_cast<int32>(Category);
			const int32 Instances = Component->GetInstanceCount();
			const double Ms = CyclesToMs(Cycles);
			const FString Mesh = MeshName(Component);
			FScopeLock Guard(&Lock);
			++Second.Proxies[Index];
			Second.ProxyInstances[Index] += Instances;
			Second.ProxyMs[Index] += Ms;
			Second.ProxyMaxInstances[Index] = FMath::Max(Second.ProxyMaxInstances[Index], Instances);
			FMeshStat& Stat = WindowMeshes[Index].FindOrAdd(Mesh);
			++Stat.Proxies;
			Stat.Instances += Instances;
			Stat.Ms += Ms;
			Stat.MaxInstances = FMath::Max(Stat.MaxInstances, Instances);
		}

		template <typename TCall>
		void TimeProxy(UInstancedStaticMeshComponent* Component, TCall&& Call)
		{
			if (GetLevel() < 2 || GProxyDepth > 0)
			{
				Call();
				return;
			}
			++GProxyDepth;
			const uint64 Start = FPlatformTime::Cycles64();
			Call();
			const uint64 Cycles = FPlatformTime::Cycles64() - Start;
			--GProxyDepth;
			RecordProxy(Component, Cycles);
		}

		void RecordActor(const AActor* Actor, const bool bSpawned)
		{
			if (!Actor || GetLevel() < 2)
			{
				return;
			}
			const bool bBuildable = Actor->IsA<AFGBuildable>();
			FScopeLock Guard(&Lock);
			(bSpawned ? Second.Spawned : Second.Destroyed)++;
			if (bBuildable)
			{
				(bSpawned ? Second.BuildablesSpawned : Second.BuildablesDestroyed)++;
			}
			FClassCount& Count = WindowClasses.FindOrAdd(FObjectKey(Actor->GetClass()));
			if (Count.Name.IsEmpty())
			{
				Count.Name = Actor->GetClass()->GetName();
			}
			(bSpawned ? Count.Spawned : Count.Destroyed)++;
		}

		void OnActorSpawned(AActor* Actor) { RecordActor(Actor, true); }
		void OnActorDestroyed(AActor* Actor) { RecordActor(Actor, false); }

		void WatchWorld(UWorld* World)
		{
			if (HandlerWorld.Get() == World)
			{
				return;
			}
			if (UWorld* Old = HandlerWorld.Get())
			{
				Old->RemoveOnActorSpawnedHandler(SpawnedHandle);
				Old->RemoveOnActorDestroyedHandler(DestroyedHandle);
			}
			HandlerWorld = World;
			if (World)
			{
				SpawnedHandle = World->AddOnActorSpawnedHandler(FOnActorSpawned::FDelegate::CreateStatic(&OnActorSpawned));
				DestroyedHandle = World->AddOnActorDestroyedHandler(FOnActorDestroyed::FDelegate::CreateStatic(&OnActorDestroyed));
			}
		}
	}

	void SetHeaders()
	{
		SetFileHeader(EFile::Render, TEXT("time_utc,uptime_s,frames,lw_adds,lw_removes,")
			TEXT("lw_proxies,lw_proxy_instances,lw_proxy_ms,lw_proxy_max_instances,")
			TEXT("frozen_proxies,frozen_proxy_instances,frozen_proxy_ms,frozen_proxy_max_instances,")
			TEXT("item_bucket_proxies,item_bucket_proxy_instances,item_bucket_proxy_ms,item_bucket_proxy_max_instances,")
			TEXT("other_proxies,other_proxy_instances,other_proxy_ms,other_proxy_max_instances,")
			TEXT("item_uploads,item_instances_uploaded,item_upload_ms,actors_spawned,actors_destroyed,buildables_spawned,buildables_destroyed"));
		SetFileHeader(EFile::RenderDetail, TEXT("time_utc,uptime_s,window_s,kind,name,count_per_s,instances_per_s,ms_per_s,max_instances,adds_per_s,removes_per_s"));
	}

	void InstallHooks(TFunctionRef<bool(const TCHAR*)> ShouldInstall, TFunctionRef<void(const TCHAR*)> NoteInstalled)
	{
		if (ShouldInstall(TEXT("Lightweight")))
		{
			SUBSCRIBE_METHOD(AAbstractInstanceManager::SetInstanced, [](auto& Scope, AAbstractInstanceManager* Self, AActor* OwnerActor, const FTransform& ActorTransform,
				const FInstanceData& InstanceData, FInstanceOwnerHandlePtr& OutHandle, bool bInitializeHidden)
			{
				Scope(Self, OwnerActor, ActorTransform, InstanceData, OutHandle, bInitializeHidden);
				if (GetLevel() >= 2)
				{
					const FString Mesh = InstanceData.StaticMesh ? InstanceData.StaticMesh->GetName() : FString(TEXT("?"));
					FScopeLock Guard(&Lock);
					++Second.Adds;
					++WindowMeshes[static_cast<int32>(ECategory::Lightweight)].FindOrAdd(Mesh).Adds;
				}
			});
			SUBSCRIBE_METHOD(AAbstractInstanceManager::RemoveInstance, [](auto& Scope, AAbstractInstanceManager* Self, FInstanceOwnerHandlePtr& Handle)
			{
				if (GetLevel() >= 2)
				{
					const FString Mesh = Handle.IsValid() ? MeshName(Handle->GetInstanceComponent()) : FString(TEXT("?"));
					FScopeLock Guard(&Lock);
					++Second.Removes;
					++WindowMeshes[static_cast<int32>(ECategory::Lightweight)].FindOrAdd(Mesh).Removes;
				}
				Scope(Self, Handle);
			});
			NoteInstalled(TEXT("Lightweight"));
		}

		if (ShouldInstall(TEXT("ProxyRebuild")))
		{
			// Every instanced mesh component builds its scene proxy here, the lightweight ones included (they don't
			// override it); the hierarchical class has its own. Hooked through each class's default object.
			SUBSCRIBE_METHOD_VIRTUAL(UInstancedStaticMeshComponent::CreateSceneProxy, GetMutableDefault<ULightweightHierarchicalInstancedStaticMeshComponent>(),
				[](auto& Scope, UInstancedStaticMeshComponent* Self)
				{
					TimeProxy(Self, [&] { Scope(Self); });
				});
			SUBSCRIBE_METHOD_VIRTUAL(UHierarchicalInstancedStaticMeshComponent::CreateSceneProxy, GetMutableDefault<UHierarchicalInstancedStaticMeshComponent>(),
				[](auto& Scope, UHierarchicalInstancedStaticMeshComponent* Self)
				{
					TimeProxy(Self, [&] { Scope(Self); });
				});
			NoteInstalled(TEXT("ProxyRebuild"));
		}

		if (ShouldInstall(TEXT("ConveyorItems")))
		{
			SUBSCRIBE_METHOD(UFGConveyorInstanceMeshBucket::SubmitToGPU, [](auto& Scope, UFGConveyorInstanceMeshBucket* Self, int32 StartID, int32 Count,
				const TArray<FRenderTransform>& CurrentPos, const TArray<FRenderTransform>& PrevPos)
			{
				if (GetLevel() < 2)
				{
					Scope(Self, StartID, Count, CurrentPos, PrevPos);
					return;
				}
				const uint64 Start = FPlatformTime::Cycles64();
				Scope(Self, StartID, Count, CurrentPos, PrevPos);
				const double Ms = CyclesToMs(FPlatformTime::Cycles64() - Start);
				FScopeLock Guard(&Lock);
				++Second.ItemUploads;
				Second.ItemInstances += FMath::Max(Count, 0);
				Second.ItemUploadMs += Ms;
			});
			NoteInstalled(TEXT("ConveyorItems"));
		}
	}

	void EmitSecond(UWorld* World, const int32 Frames)
	{
		WatchWorld(World);
		FSecond Taken;
		{
			FScopeLock Guard(&Lock);
			Taken = Second;
			Second = FSecond();
		}
		FOutput& Output = FOutput::Get();
		if (!Output.IsActive() || GetLevel() < 2)
		{
			return;
		}
		FString Row = FString::Printf(TEXT("%s,%d,%u,%u"), *Output.TimeColumns(), Frames, Taken.Adds, Taken.Removes);
		for (int32 Index = 0; Index < NumCategories; ++Index)
		{
			Row += FString::Printf(TEXT(",%u,%llu,%.3f,%d"), Taken.Proxies[Index], Taken.ProxyInstances[Index], Taken.ProxyMs[Index], Taken.ProxyMaxInstances[Index]);
		}
		Row += FString::Printf(TEXT(",%u,%llu,%.3f,%u,%u,%u,%u"), Taken.ItemUploads, Taken.ItemInstances, Taken.ItemUploadMs, Taken.Spawned, Taken.Destroyed,
			Taken.BuildablesSpawned, Taken.BuildablesDestroyed);
		Output.Write(EFile::Render, MoveTemp(Row));

		// Console variables that change what the conveyor and instance renderers do; a change is marked so a manual
		// A/B test (e.g. CSS.Conveyor.pause 1) can be found in the data.
		const FString CVars = ReadCVars(TEXT(", "), false);
		if (CVars != LastCVars)
		{
			if (!LastCVars.IsEmpty())
			{
				FCollector::Get().Mark(FString::Printf(TEXT("render console variables: %s"), *CVars), TEXT("TickProfiler"));
			}
			LastCVars = CVars;
		}
	}

	void EmitWindow(UWorld* World, const double WindowSeconds)
	{
		TMap<FString, FMeshStat> Meshes[NumCategories];
		TMap<FObjectKey, FClassCount> Classes;
		{
			FScopeLock Guard(&Lock);
			for (int32 Index = 0; Index < NumCategories; ++Index)
			{
				Meshes[Index] = MoveTemp(WindowMeshes[Index]);
				WindowMeshes[Index].Reset();
			}
			Classes = MoveTemp(WindowClasses);
			WindowClasses.Reset();
		}
		FOutput& Output = FOutput::Get();
		if (!Output.IsActive() || GetLevel() < 2 || !World)
		{
			return;
		}
		const double Window = FMath::Max(WindowSeconds, 1e-3);
		const FString Time = Output.TimeColumns();
		constexpr int32 TopRows = 20;

		for (int32 Index = 0; Index < NumCategories; ++Index)
		{
			TArray<TPair<FString, FMeshStat>> Sorted = Meshes[Index].Array();
			Sorted.Sort([](const TPair<FString, FMeshStat>& A, const TPair<FString, FMeshStat>& B)
			{
				return A.Value.Instances + A.Value.Adds + A.Value.Removes > B.Value.Instances + B.Value.Adds + B.Value.Removes;
			});
			for (int32 Row = 0; Row < FMath::Min(Sorted.Num(), TopRows); ++Row)
			{
				const FMeshStat& Stat = Sorted[Row].Value;
				Output.Write(EFile::RenderDetail, FString::Printf(TEXT("%s,%.1f,proxy_%s,%s,%.2f,%.1f,%.3f,%d,%.2f,%.2f"), *Time, Window, CategoryName(static_cast<ECategory>(Index)),
					*CsvField(Sorted[Row].Key), Stat.Proxies / Window, Stat.Instances / Window, Stat.Ms / Window, Stat.MaxInstances, Stat.Adds / Window, Stat.Removes / Window));
			}
		}
		TArray<FClassCount> ClassList;
		Classes.GenerateValueArray(ClassList);
		for (const bool bSpawned : {true, false})
		{
			ClassList.Sort([bSpawned](const FClassCount& A, const FClassCount& B) { return bSpawned ? A.Spawned > B.Spawned : A.Destroyed > B.Destroyed; });
			for (int32 Row = 0; Row < FMath::Min(ClassList.Num(), TopRows); ++Row)
			{
				const uint32 Count = bSpawned ? ClassList[Row].Spawned : ClassList[Row].Destroyed;
				if (Count == 0)
				{
					break;
				}
				Output.Write(EFile::RenderDetail, FString::Printf(TEXT("%s,%.1f,%s,%s,%.2f,0,0,0,0,0"), *Time, Window, bSpawned ? TEXT("spawned") : TEXT("destroyed"),
					*CsvField(ClassList[Row].Name), Count / Window));
			}
		}

		// Census: what the instanced mesh components hold now, and how many conveyors draw items or hold frozen ones.
		const uint64 Start = FPlatformTime::Cycles64();
		struct FCensus
		{
			int32 Components = 0;
			int64 Instances = 0;
			int32 MaxInstances = 0;
		};
		FCensus PerCategory[NumCategories];
		TMap<FString, FCensus> PerMesh[NumCategories];
		for (TObjectIterator<UInstancedStaticMeshComponent> It(RF_ClassDefaultObject, true, EInternalObjectFlags::Garbage); It; ++It)
		{
			UInstancedStaticMeshComponent* Component = *It;
			if (Component->GetWorld() != World || !Component->IsRegistered())
			{
				continue;
			}
			const int32 Index = static_cast<int32>(CategoryOf(Component));
			const int32 Instances = Component->GetInstanceCount();
			for (FCensus* Census : {&PerCategory[Index], &PerMesh[Index].FindOrAdd(MeshName(Component))})
			{
				++Census->Components;
				Census->Instances += Instances;
				Census->MaxInstances = FMath::Max(Census->MaxInstances, Instances);
			}
		}
		int32 Conveyors = 0;
		int32 Significant = 0;
		int32 WithFrozen = 0;
		for (TActorIterator<AFGBuildableConveyorBase> It(World); It; ++It)
		{
			++Conveyors;
			Significant += It->GetIsSignificant() ? 1 : 0;
			WithFrozen += It->GetHasAnyStaticInstances() ? 1 : 0;
		}

		FString Json = FString::Printf(TEXT("{\"time_utc\":\"%s\",\"uptime_s\":%.3f,\"conveyors\":%d,\"conveyors_significant\":%d,\"conveyors_with_frozen_items\":%d,\"categories\":{"),
			*FDateTime::UtcNow().ToIso8601(), Output.GetUptime(), Conveyors, Significant, WithFrozen);
		for (int32 Index = 0; Index < NumCategories; ++Index)
		{
			const FCensus& Census = PerCategory[Index];
			Json += FString::Printf(TEXT("%s\"%s\":{\"components\":%d,\"instances\":%lld,\"max_per_component\":%d,\"top\":["), Index ? TEXT(",") : TEXT(""),
				CategoryName(static_cast<ECategory>(Index)), Census.Components, Census.Instances, Census.MaxInstances);
			TArray<TPair<FString, FCensus>> Sorted = PerMesh[Index].Array();
			Sorted.Sort([](const TPair<FString, FCensus>& A, const TPair<FString, FCensus>& B) { return A.Value.Instances > B.Value.Instances; });
			for (int32 Row = 0; Row < FMath::Min(Sorted.Num(), 12); ++Row)
			{
				Json += FString::Printf(TEXT("%s{\"mesh\":\"%s\",\"components\":%d,\"instances\":%lld,\"max_per_component\":%d}"), Row ? TEXT(",") : TEXT(""),
					*Sorted[Row].Key.ReplaceCharWithEscapedChar(), Sorted[Row].Value.Components, Sorted[Row].Value.Instances, Sorted[Row].Value.MaxInstances);
			}
			Json += TEXT("]}");
		}
		Json += FString::Printf(TEXT("},\"cvars\":{%s},\"census_ms\":%.2f}"), *ReadCVars(TEXT(","), true), CyclesToMs(FPlatformTime::Cycles64() - Start));
		Output.Write(EFile::RenderCensus, MoveTemp(Json));
	}
}
