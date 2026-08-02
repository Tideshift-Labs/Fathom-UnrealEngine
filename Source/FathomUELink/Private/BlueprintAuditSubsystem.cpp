#include "BlueprintAuditSubsystem.h"

#include "BlueprintAuditor.h"
#include "FathomUELinkModule.h"
#include "Async/Async.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Engine/Blueprint.h"
#include "Engine/DataAsset.h"
#include "Engine/DataTable.h"
#include "StructUtils/UserDefinedStruct.h"
#include "FathomControlRig.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Audit/AuditFileUtils.h"
#include "Audit/AuditLoadGuard.h"
#include "Audit/MaterialAuditor.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceConstant.h"
#include "BehaviorTree/BehaviorTree.h"
#include "Audit/AuditExtensionRegistry.h"
#include "UObject/ObjectSaveContext.h"
#include "Editor.h"
#include "Misc/App.h"
#include "Misc/CoreMisc.h"
#include "Misc/ScopedSlowTask.h"

void UBlueprintAuditSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	// The commandlet handles its own auditing. Skip on-save hooks, stale
	// check, and manifest write during commandlets, cook, and unattended
	// runs (UAT packaging) to avoid interfering with batch runs and to
	// keep packaging output clean.
	if (IsRunningCommandlet() || IsRunningCookCommandlet() || FApp::IsUnattended())
	{
		return;
	}

	UPackage::PackageSavedWithContextEvent.AddUObject(this, &UBlueprintAuditSubsystem::OnPackageSaved);

	IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
	AssetRegistry.OnAssetRemoved().AddUObject(this, &UBlueprintAuditSubsystem::OnAssetRemoved);
	AssetRegistry.OnAssetRenamed().AddUObject(this, &UBlueprintAuditSubsystem::OnAssetRenamed);

	// Schedule the stale-check state machine
	StaleCheckPhase = EStaleCheckPhase::WaitingForRegistry;
	StaleCheckTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
		FTickerDelegate::CreateUObject(this, &UBlueprintAuditSubsystem::OnStaleCheckTick));

	FAuditFileUtils::WriteAuditManifest();

	UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Subsystem initialized, watching for Blueprint saves."));
}

void UBlueprintAuditSubsystem::Deinitialize()
{
	// 1. Remove ticker (prevents new ticks)
	if (StaleCheckTickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(StaleCheckTickerHandle);
		StaleCheckTickerHandle.Reset();
	}

	// 2. Remove event delegates (prevents new OnPackageSaved calls)
	UPackage::PackageSavedWithContextEvent.RemoveAll(this);

	if (FModuleManager::Get().IsModuleLoaded("AssetRegistry"))
	{
		IAssetRegistry& AssetRegistry = FModuleManager::GetModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
		AssetRegistry.OnAssetRemoved().RemoveAll(this);
		AssetRegistry.OnAssetRenamed().RemoveAll(this);
	}

	// 3. Wait on all background futures with a 5-second total timeout
	const double WaitStart = FPlatformTime::Seconds();
	constexpr double TimeoutSec = 5.0;

	if (Phase2Future.IsValid())
	{
		const double Remaining = TimeoutSec - (FPlatformTime::Seconds() - WaitStart);
		if (Remaining > 0)
		{
			Phase2Future.WaitFor(FTimespan::FromSeconds(Remaining));
		}
	}

	for (TFuture<void>& F : PendingFutures)
	{
		if (F.IsValid())
		{
			const double Remaining = TimeoutSec - (FPlatformTime::Seconds() - WaitStart);
			if (Remaining > 0)
			{
				F.WaitFor(FTimespan::FromSeconds(Remaining));
			}
		}
	}

	const double WaitElapsed = FPlatformTime::Seconds() - WaitStart;
	if (WaitElapsed >= TimeoutSec)
	{
		UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Shutdown timed out after %.1fs waiting for background tasks"), WaitElapsed);
	}

	PendingFutures.Empty();

	// 4. Clear the crash breadcrumb. Reaching here means we shut down cleanly, so
	// nothing we loaded should be quarantined on the next launch.
	FAuditLoadGuard::ClearBreadcrumb();

	UE_LOG(LogFathomUELink, Log, TEXT("Fathom: Subsystem deinitialized."));

	Super::Deinitialize();
}

void UBlueprintAuditSubsystem::OnPackageSaved(const FString& PackageFileName, UPackage* Package, FObjectPostSaveContext ObjectSaveContext)
{
	if (!Package)
	{
		return;
	}

	// Skip procedural/cook saves
	if (ObjectSaveContext.IsCooking() || ObjectSaveContext.IsProceduralSave())
	{
		return;
	}

	if (!FAuditFileUtils::IsAuditablePackage(Package->GetName()))
	{
		return;
	}

	// Walk all objects in the saved package, looking for auditable assets
	ForEachObjectWithPackage(Package, [this](UObject* Object)
	{
#if FATHOM_HAS_CONTROLRIG_BLUEPRINT
		if (const UControlRigBlueprint* CRBP = Cast<UControlRigBlueprint>(Object))
		{
			FControlRigAuditData Data = FBlueprintAuditor::GatherControlRigData(CRBP);

			{
				FScopeLock Lock(&InFlightLock);
				if (InFlightPackages.Contains(Data.PackageName))
				{
					return true;
				}
			}

			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Dispatching async audit for saved ControlRig %s"), *Data.Name);
			DispatchBackgroundWrite(MoveTemp(Data));
		}
		else
#endif
		if (const UBlueprint* BP = Cast<UBlueprint>(Object))
		{
			if (!FBlueprintAuditor::IsSupportedBlueprintClass(BP->GetClass()->GetClassPathName()))
			{
				return true; // skip unsupported Blueprint subclasses
			}
			FBlueprintAuditData Data = FBlueprintAuditor::GatherBlueprintData(BP);

			{
				FScopeLock Lock(&InFlightLock);
				if (InFlightPackages.Contains(Data.PackageName))
				{
					UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: %s already in-flight, skipping"), *Data.PackageName);
					return true;
				}
			}

			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Dispatching async audit for saved Blueprint %s"), *Data.Name);
			DispatchBackgroundWrite(MoveTemp(Data));
		}
		else if (const UDataTable* DT = Cast<UDataTable>(Object))
		{
			FDataTableAuditData Data = FBlueprintAuditor::GatherDataTableData(DT);

			{
				FScopeLock Lock(&InFlightLock);
				if (InFlightPackages.Contains(Data.PackageName))
				{
					return true;
				}
			}

			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Dispatching async audit for saved DataTable %s"), *Data.Name);
			DispatchBackgroundWrite(MoveTemp(Data));
		}
		else if (const UUserDefinedStruct* UDS = Cast<UUserDefinedStruct>(Object))
		{
			FUserDefinedStructAuditData Data = FBlueprintAuditor::GatherUserDefinedStructData(UDS);

			{
				FScopeLock Lock(&InFlightLock);
				if (InFlightPackages.Contains(Data.PackageName))
				{
					return true;
				}
			}

			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Dispatching async audit for saved UserDefinedStruct %s"), *Data.Name);
			DispatchBackgroundWrite(MoveTemp(Data));
		}
		else if (const UBehaviorTree* BT = Cast<UBehaviorTree>(Object))
		{
			FBehaviorTreeAuditData Data = FBehaviorTreeAuditor::GatherData(BT);

			{
				FScopeLock Lock(&InFlightLock);
				if (InFlightPackages.Contains(Data.PackageName))
				{
					return true;
				}
			}

			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Dispatching async audit for saved BehaviorTree %s"), *Data.Name);
			DispatchBackgroundWrite(MoveTemp(Data));
		}
		else if (const UMaterialInterface* Mat = Cast<UMaterialInterface>(Object))
		{
			FMaterialAuditData Data = FMaterialAuditor::GatherData(Mat);

			{
				FScopeLock Lock(&InFlightLock);
				if (InFlightPackages.Contains(Data.PackageName))
				{
					return true;
				}
			}

			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Dispatching async audit for saved Material %s"), *Data.Name);
			DispatchBackgroundWrite(MoveTemp(Data));
		}
		else
		{
			// Try registered extension auditors first (e.g. StateTree, which inherits UDataAsset)
			bool bHandledByExtension = false;
			for (const auto& Ext : FAuditExtensionRegistry::Get().GetExtensions())
			{
				if (Ext.TryAuditSavedObject)
				{
					TOptional<FAuditWriteTask> Task = Ext.TryAuditSavedObject(Object);
					if (Task.IsSet())
					{
						{
							FScopeLock Lock(&InFlightLock);
							if (InFlightPackages.Contains(Task->PackageName))
							{
								bHandledByExtension = true;
								break;
							}
						}

						UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Dispatching async audit for saved %s asset %s"),
							*Ext.Name.ToString(), *Task->PackageName);
						DispatchBackgroundWriteTask(MoveTemp(*Task));
						bHandledByExtension = true;
						break;
					}
				}
			}

			// Fall back to generic DataAsset auditor
			if (!bHandledByExtension)
			{
				if (const UDataAsset* DA = Cast<UDataAsset>(Object))
				{
					FDataAssetAuditData Data = FBlueprintAuditor::GatherDataAssetData(DA);

					{
						FScopeLock Lock(&InFlightLock);
						if (InFlightPackages.Contains(Data.PackageName))
						{
							return true;
						}
					}

					UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Dispatching async audit for saved DataAsset %s"), *Data.Name);
					DispatchBackgroundWrite(MoveTemp(Data));
				}
			}
		}
		return true; // continue iteration
	});
}

void UBlueprintAuditSubsystem::OnAssetRemoved(const FAssetData& AssetData)
{
	const FString PackageName = AssetData.PackageName.ToString();
	if (!FAuditFileUtils::IsAuditablePackage(PackageName))
	{
		return;
	}

	bool bHandled = AssetData.IsInstanceOf(UBlueprint::StaticClass()) ||
		AssetData.IsInstanceOf(UDataTable::StaticClass()) ||
		AssetData.IsInstanceOf(UUserDefinedStruct::StaticClass()) ||
		AssetData.IsInstanceOf(UDataAsset::StaticClass()) ||
		AssetData.IsInstanceOf(UMaterialInterface::StaticClass()) ||
		AssetData.IsInstanceOf(UBehaviorTree::StaticClass());

	if (!bHandled)
	{
		for (const auto& Ext : FAuditExtensionRegistry::Get().GetExtensions())
		{
			if (Ext.IsHandledAsset && Ext.IsHandledAsset(AssetData))
			{
				bHandled = true;
				break;
			}
		}
	}

	if (bHandled)
	{
		FBlueprintAuditor::DeleteAuditFile(FBlueprintAuditor::GetAuditOutputPath(PackageName));
	}
}

void UBlueprintAuditSubsystem::OnAssetRenamed(const FAssetData& AssetData, const FString& OldObjectPath)
{
	const FString OldPackageName = FPackageName::ObjectPathToPackageName(OldObjectPath);
	if (!FAuditFileUtils::IsAuditablePackage(OldPackageName))
	{
		return;
	}

	bool bHandled = AssetData.IsInstanceOf(UBlueprint::StaticClass()) ||
		AssetData.IsInstanceOf(UDataTable::StaticClass()) ||
		AssetData.IsInstanceOf(UUserDefinedStruct::StaticClass()) ||
		AssetData.IsInstanceOf(UDataAsset::StaticClass()) ||
		AssetData.IsInstanceOf(UMaterialInterface::StaticClass()) ||
		AssetData.IsInstanceOf(UBehaviorTree::StaticClass());

	if (!bHandled)
	{
		for (const auto& Ext : FAuditExtensionRegistry::Get().GetExtensions())
		{
			if (Ext.IsHandledAsset && Ext.IsHandledAsset(AssetData))
			{
				bHandled = true;
				break;
			}
		}
	}

	if (bHandled)
	{
		FBlueprintAuditor::DeleteAuditFile(FBlueprintAuditor::GetAuditOutputPath(OldPackageName));
	}
}

bool UBlueprintAuditSubsystem::OnStaleCheckTick(float DeltaTime)
{
	switch (StaleCheckPhase)
	{
	case EStaleCheckPhase::WaitingForRegistry:
	{
		IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
		if (AssetRegistry.IsLoadingAssets())
		{
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Asset registry still loading, deferring stale check..."));
			return true; // keep ticking
		}

		StaleCheckPhase = EStaleCheckPhase::BuildingList;
		return true;
	}

	case EStaleCheckPhase::BuildingList:
	{
		StaleCheckStartTime = FPlatformTime::Seconds();

		IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
		StaleCheckEntries.Reset();

		// Decide, before anything is loaded, which packages are fatal to touch.
		// The registry has finished scanning by this point.
		FAuditLoadGuard::Initialize(AssetRegistry);

		// Blueprints
		{
			TArray<FAssetData> AllBlueprints;
			AssetRegistry.GetAssetsByClass(UBlueprint::StaticClass()->GetClassPathName(), AllBlueprints, true);

			for (const FAssetData& Asset : AllBlueprints)
			{
				const FString PackageName = Asset.PackageName.ToString();
				if (!FAuditFileUtils::IsAuditablePackage(PackageName))
				{
					continue;
				}

				if (!FBlueprintAuditor::IsSupportedBlueprintClass(Asset.AssetClassPath))
				{
					UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Skipping unsupported Blueprint class %s (%s)"),
						*PackageName, *Asset.AssetClassPath.ToString());
					continue;
				}

				FStaleCheckEntry Entry;
				Entry.PackageName = PackageName;
				Entry.SourcePath = FBlueprintAuditor::GetSourceFilePath(PackageName);
				Entry.AuditPath = FBlueprintAuditor::GetAuditOutputPath(PackageName);
				Entry.AssetType = EAuditAssetType::Blueprint;
				StaleCheckEntries.Add(MoveTemp(Entry));
			}
		}

		// DataTables
		{
			TArray<FAssetData> AllDataTables;
			AssetRegistry.GetAssetsByClass(UDataTable::StaticClass()->GetClassPathName(), AllDataTables, false);

			for (const FAssetData& Asset : AllDataTables)
			{
				const FString PackageName = Asset.PackageName.ToString();
				if (!FAuditFileUtils::IsAuditablePackage(PackageName))
				{
					continue;
				}

				FStaleCheckEntry Entry;
				Entry.PackageName = PackageName;
				Entry.SourcePath = FBlueprintAuditor::GetSourceFilePath(PackageName);
				Entry.AuditPath = FBlueprintAuditor::GetAuditOutputPath(PackageName);
				Entry.AssetType = EAuditAssetType::DataTable;
				StaleCheckEntries.Add(MoveTemp(Entry));
			}
		}

		// DataAssets
		{
			TArray<FAssetData> AllDataAssets;
			AssetRegistry.GetAssetsByClass(UDataAsset::StaticClass()->GetClassPathName(), AllDataAssets, true);

			const auto& Extensions = FAuditExtensionRegistry::Get().GetExtensions();

			for (const FAssetData& Asset : AllDataAssets)
			{
				const FString PackageName = Asset.PackageName.ToString();
				if (!FAuditFileUtils::IsAuditablePackage(PackageName))
				{
					continue;
				}

				// Skip assets handled by extension auditors (e.g. StateTree inherits UDataAsset)
				bool bHandledByExtension = false;
				for (const auto& Ext : Extensions)
				{
					if (Ext.IsHandledAsset && Ext.IsHandledAsset(Asset))
					{
						bHandledByExtension = true;
						break;
					}
				}
				if (bHandledByExtension)
				{
					continue;
				}

				FStaleCheckEntry Entry;
				Entry.PackageName = PackageName;
				Entry.SourcePath = FBlueprintAuditor::GetSourceFilePath(PackageName);
				Entry.AuditPath = FBlueprintAuditor::GetAuditOutputPath(PackageName);
				Entry.AssetType = EAuditAssetType::DataAsset;
				StaleCheckEntries.Add(MoveTemp(Entry));
			}
		}

		// UserDefinedStructs
		{
			TArray<FAssetData> AllStructs;
			AssetRegistry.GetAssetsByClass(UUserDefinedStruct::StaticClass()->GetClassPathName(), AllStructs, false);

			for (const FAssetData& Asset : AllStructs)
			{
				const FString PackageName = Asset.PackageName.ToString();
				if (!FAuditFileUtils::IsAuditablePackage(PackageName))
				{
					continue;
				}

				FStaleCheckEntry Entry;
				Entry.PackageName = PackageName;
				Entry.SourcePath = FBlueprintAuditor::GetSourceFilePath(PackageName);
				Entry.AuditPath = FBlueprintAuditor::GetAuditOutputPath(PackageName);
				Entry.AssetType = EAuditAssetType::UserDefinedStruct;
				StaleCheckEntries.Add(MoveTemp(Entry));
			}
		}

		// Materials
		{
			TArray<FAssetData> AllMaterials;
			AssetRegistry.GetAssetsByClass(UMaterial::StaticClass()->GetClassPathName(), AllMaterials, false);

			for (const FAssetData& Asset : AllMaterials)
			{
				const FString PackageName = Asset.PackageName.ToString();
				if (!FAuditFileUtils::IsAuditablePackage(PackageName))
				{
					continue;
				}

				FStaleCheckEntry Entry;
				Entry.PackageName = PackageName;
				Entry.SourcePath = FBlueprintAuditor::GetSourceFilePath(PackageName);
				Entry.AuditPath = FBlueprintAuditor::GetAuditOutputPath(PackageName);
				Entry.AssetType = EAuditAssetType::Material;
				StaleCheckEntries.Add(MoveTemp(Entry));
			}
		}

		// Material Instances
		{
			TArray<FAssetData> AllMaterialInstances;
			AssetRegistry.GetAssetsByClass(UMaterialInstanceConstant::StaticClass()->GetClassPathName(), AllMaterialInstances, false);

			for (const FAssetData& Asset : AllMaterialInstances)
			{
				const FString PackageName = Asset.PackageName.ToString();
				if (!FAuditFileUtils::IsAuditablePackage(PackageName))
				{
					continue;
				}

				FStaleCheckEntry Entry;
				Entry.PackageName = PackageName;
				Entry.SourcePath = FBlueprintAuditor::GetSourceFilePath(PackageName);
				Entry.AuditPath = FBlueprintAuditor::GetAuditOutputPath(PackageName);
				Entry.AssetType = EAuditAssetType::Material;
				StaleCheckEntries.Add(MoveTemp(Entry));
			}
		}

		// BehaviorTrees
		{
			TArray<FAssetData> AllBTs;
			AssetRegistry.GetAssetsByClass(UBehaviorTree::StaticClass()->GetClassPathName(), AllBTs, false);

			for (const FAssetData& Asset : AllBTs)
			{
				const FString PackageName = Asset.PackageName.ToString();
				if (!FAuditFileUtils::IsAuditablePackage(PackageName))
				{
					continue;
				}

				FStaleCheckEntry Entry;
				Entry.PackageName = PackageName;
				Entry.SourcePath = FBlueprintAuditor::GetSourceFilePath(PackageName);
				Entry.AuditPath = FBlueprintAuditor::GetAuditOutputPath(PackageName);
				Entry.AssetType = EAuditAssetType::BehaviorTree;
				StaleCheckEntries.Add(MoveTemp(Entry));
			}
		}

		// Extension auditors (e.g. StateTree)
		for (const auto& Ext : FAuditExtensionRegistry::Get().GetExtensions())
		{
			if (Ext.BuildStaleCheckList)
			{
				Ext.BuildStaleCheckList(AssetRegistry, StaleCheckEntries);
			}
		}

		// Filter once, after extensions have contributed, so every auditor is
		// covered whether or not it checked for itself.
		FilterUnloadableStaleEntries();

		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Stale check Phase 1 complete: %d assets to check"), StaleCheckEntries.Num());

		// Dispatch Phase 2 to a background thread: hash comparison
		TArray<FStaleCheckEntry> EntriesCopy = StaleCheckEntries;
		Phase2Future = Async(EAsyncExecution::ThreadPool, [Entries = MoveTemp(EntriesCopy)]() -> TArray<FStaleCheckEntry>
		{
			TArray<FStaleCheckEntry> StaleResults;

			for (const FStaleCheckEntry& Entry : Entries)
			{
				if (Entry.SourcePath.IsEmpty())
				{
					continue;
				}

				const FString CurrentHash = FBlueprintAuditor::ComputeFileHash(Entry.SourcePath);
				if (CurrentHash.IsEmpty())
				{
					continue;
				}

				FString StoredHash;
				FString FileContent;
				if (FFileHelper::LoadFileToString(FileContent, *Entry.AuditPath))
				{
					const FString HashPrefix = TEXT("Hash: ");
					int32 Pos = FileContent.Find(HashPrefix);
					if (Pos != INDEX_NONE)
					{
						Pos += HashPrefix.Len();
						int32 EndPos = FileContent.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Pos);
						if (EndPos == INDEX_NONE)
						{
							EndPos = FileContent.Len();
						}
						StoredHash = FileContent.Mid(Pos, EndPos - Pos).TrimEnd();
					}
				}

				if (CurrentHash != StoredHash)
				{
					StaleResults.Add(Entry);
				}
			}

			return StaleResults;
		});

		StaleCheckPhase = EStaleCheckPhase::BackgroundHash;
		return true;
	}

	case EStaleCheckPhase::BackgroundHash:
	{
		if (!Phase2Future.IsReady())
		{
			return true; // keep polling
		}

		StaleEntries = Phase2Future.Get();
		StaleProcessIndex = 0;
		StaleReAuditedCount = 0;
		StaleFailedCount = 0;
		AssetsSinceGC = 0;
		TickFrameCounter = 0;

		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Stale check Phase 2 complete: %d stale asset(s) to re-audit"), StaleEntries.Num());

		if (StaleEntries.Num() == 0)
		{
			StaleCheckPhase = EStaleCheckPhase::Done;
			return true;
		}

		// Branch on size: above threshold gets a visible cancelable dialog;
		// below threshold uses invisible per-frame pacing.
		StaleCheckPhase = (StaleEntries.Num() >= SlowTaskThreshold)
			? EStaleCheckPhase::ProcessingStaleWithProgress
			: EStaleCheckPhase::ProcessingStale;
		return true;
	}

	case EStaleCheckPhase::ProcessingStale:
	{
		// Nothing below this point may run while the engine has loads of its own
		// in flight. See IsSafeToLoadAssetsNow.
		if (!WaitForEditorIdle())
		{
			return true;
		}

		// Pace one entry every Nth tick. LoadObject is the indivisible hitch unit;
		// spacing keeps each individual frame freeze short and gives the editor
		// breathing room between hitches.
		if (++TickFrameCounter < FramesPerStaleEntry)
		{
			return true;
		}
		TickFrameCounter = 0;

		ProcessSingleStaleEntry(StaleEntries[StaleProcessIndex]);
		++StaleProcessIndex;

		if (++AssetsSinceGC >= GCInterval)
		{
			if (!IsGarbageCollecting())
			{
				CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
			}
			AssetsSinceGC = 0;
		}

		if (StaleProcessIndex >= StaleEntries.Num())
		{
			StaleCheckPhase = EStaleCheckPhase::Done;
		}

		return true;
	}

	case EStaleCheckPhase::ProcessingStaleWithProgress:
	{
		if (!WaitForEditorIdle())
		{
			return true;
		}

		// Run synchronously inside an FScopedSlowTask. This blocks the ticker for
		// the duration of the bulk re-audit, but the slow task pumps Slate during
		// EnterProgressFrame so the editor remains responsive (dialog redraws,
		// cancel button works). Used when the stale count is large enough that
		// invisible ticker pacing would mean minutes of mystery freezes.
		if (!RunStaleProcessingWithProgressDialog())
		{
			// Stopped early because the editor started loading something. Resume
			// from StaleProcessIndex once it settles again.
			return true;
		}

		StaleCheckPhase = EStaleCheckPhase::Done;
		return true;
	}

	case EStaleCheckPhase::Done:
	{
		const double Elapsed = FPlatformTime::Seconds() - StaleCheckStartTime;
		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Stale check complete: %d scanned, %d re-audited, %d failed in %.2fs"),
			StaleCheckEntries.Num(), StaleReAuditedCount, StaleFailedCount, Elapsed);

		SweepOrphanedAuditFiles();

		// Tell the user what was left out, and why. A silently absent audit file
		// is indistinguishable from a Fathom bug.
		FAuditLoadGuard::WriteSkipReport();
		FAuditFileUtils::WriteAuditManifest();

		// Clean up state
		StaleCheckEntries.Empty();
		StaleEntries.Empty();
		StaleCheckPhase = EStaleCheckPhase::Idle;
		StaleCheckTickerHandle.Reset();
		return false; // unregister ticker
	}

	default:
		return false;
	}
}

bool UBlueprintAuditSubsystem::IsPlayInEditorActive()
{
	return GEditor != nullptr && GEditor->PlayWorld != nullptr;
}

bool UBlueprintAuditSubsystem::IsSafeToLoadAssetsNow(FString& OutReason)
{
	if (IsPlayInEditorActive())
	{
		OutReason = TEXT("a PIE session is running");
		return false;
	}

	if (IsAsyncLoading())
	{
		OutReason = TEXT("async loading is in flight");
		return false;
	}

	if (UE::GetIsEditorLoadingPackage())
	{
		OutReason = TEXT("the editor is loading a package");
		return false;
	}

	if (IsGarbageCollecting())
	{
		OutReason = TEXT("garbage collection is running");
		return false;
	}

	OutReason.Reset();
	return true;
}

bool UBlueprintAuditSubsystem::WaitForEditorIdle()
{
	if (bIdleGateBypassed)
	{
		return true;
	}

	const double Now = FPlatformTime::Seconds();
	if (IdleWaitStartTime == 0.0)
	{
		IdleWaitStartTime = Now;
	}

	FString Reason;
	if (!IsSafeToLoadAssetsNow(Reason))
	{
		EditorIdleSince = 0.0;

		// A PIE session always ends, and auditing during one would hitch it badly.
		// Wait it out without burning the give-up budget.
		if (IsPlayInEditorActive())
		{
			IdleWaitStartTime = Now;
		}
		else if (Now - IdleWaitStartTime >= MaxIdleWaitSeconds)
		{
			bIdleGateBypassed = true;
			UE_LOG(LogFathomUELink, Warning,
				TEXT("Fathom: The editor has not gone idle after %.0fs (%s). Proceeding with the audit anyway. ")
				TEXT("If this crashes, the asset is named in Saved/Fathom/quarantine.txt and skipped next launch."),
				MaxIdleWaitSeconds, *Reason);
			return true;
		}

		if (Now - LastIdleLogTime >= IdleLogIntervalSeconds)
		{
			LastIdleLogTime = Now;
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Deferring audit loads, %s."), *Reason);
		}
		return false;
	}

	if (EditorIdleSince == 0.0)
	{
		EditorIdleSince = Now;
	}

	return (Now - EditorIdleSince) >= IdleSettleSeconds;
}

void UBlueprintAuditSubsystem::FilterUnloadableStaleEntries()
{
	const int32 BeforeCount = StaleCheckEntries.Num();
	if (BeforeCount == 0)
	{
		return;
	}

	StaleCheckEntries.RemoveAll([](const FStaleCheckEntry& Entry)
	{
		return FAuditLoadGuard::IsUnloadable(Entry.PackageName);
	});

	const int32 RemovedCount = BeforeCount - StaleCheckEntries.Num();
	if (RemovedCount > 0)
	{
		// Log the blast radius explicitly: one broken asset can taint a large
		// share of a project, and losing that much coverage should be visible.
		UE_LOG(LogFathomUELink, Warning,
			TEXT("Fathom: Excluding %d of %d asset(s) (%.1f%%) from the audit because they cannot be safely loaded. ")
			TEXT("See Saved/Fathom/skipped.md."),
			RemovedCount, BeforeCount, 100.0f * RemovedCount / BeforeCount);
	}
}

void UBlueprintAuditSubsystem::ProcessSingleStaleEntry(const FStaleCheckEntry& StaleEntry)
{
	const FString& PackageName = StaleEntry.PackageName;

	// Cover the gather passes too, not just the load. A crash anywhere in here
	// repeats on every editor launch, and the quarantine is what breaks the loop.
	const FScopedAuditBreadcrumb Breadcrumb(PackageName);

	switch (StaleEntry.AssetType)
	{
	case EAuditAssetType::Blueprint:
	{
		UBlueprint* BP = Cast<UBlueprint>(FAuditLoadGuard::TryLoadAuditableAsset(PackageName));
		if (!BP)
		{
			++StaleFailedCount;
			UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load Blueprint %s for re-audit"), *PackageName);
			return;
		}
#if FATHOM_HAS_CONTROLRIG_BLUEPRINT
		if (const UControlRigBlueprint* CRBP = Cast<UControlRigBlueprint>(BP))
		{
			FControlRigAuditData Data = FBlueprintAuditor::GatherControlRigData(CRBP);
			DispatchBackgroundWrite(MoveTemp(Data));
		}
		else
#endif
		{
			FBlueprintAuditData Data = FBlueprintAuditor::GatherBlueprintData(BP);
			DispatchBackgroundWrite(MoveTemp(Data));
		}
		++StaleReAuditedCount;
		return;
	}
	case EAuditAssetType::DataTable:
	{
		UDataTable* DT = Cast<UDataTable>(FAuditLoadGuard::TryLoadAuditableAsset(PackageName));
		if (!DT)
		{
			++StaleFailedCount;
			UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load DataTable %s for re-audit"), *PackageName);
			return;
		}
		FDataTableAuditData Data = FBlueprintAuditor::GatherDataTableData(DT);
		DispatchBackgroundWrite(MoveTemp(Data));
		++StaleReAuditedCount;
		return;
	}
	case EAuditAssetType::DataAsset:
	{
		UDataAsset* DA = Cast<UDataAsset>(FAuditLoadGuard::TryLoadAuditableAsset(PackageName));
		if (!DA)
		{
			++StaleFailedCount;
			UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load DataAsset %s for re-audit"), *PackageName);
			return;
		}
		FDataAssetAuditData Data = FBlueprintAuditor::GatherDataAssetData(DA);
		DispatchBackgroundWrite(MoveTemp(Data));
		++StaleReAuditedCount;
		return;
	}
	case EAuditAssetType::UserDefinedStruct:
	{
		UUserDefinedStruct* UDS = Cast<UUserDefinedStruct>(FAuditLoadGuard::TryLoadAuditableAsset(PackageName));
		if (!UDS)
		{
			++StaleFailedCount;
			UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load UserDefinedStruct %s for re-audit"), *PackageName);
			return;
		}
		FUserDefinedStructAuditData Data = FBlueprintAuditor::GatherUserDefinedStructData(UDS);
		DispatchBackgroundWrite(MoveTemp(Data));
		++StaleReAuditedCount;
		return;
	}
	case EAuditAssetType::Material:
	{
		UMaterialInterface* Mat = Cast<UMaterialInterface>(FAuditLoadGuard::TryLoadAuditableAsset(PackageName));
		if (!Mat)
		{
			++StaleFailedCount;
			UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load Material %s for re-audit"), *PackageName);
			return;
		}
		FMaterialAuditData Data = FMaterialAuditor::GatherData(Mat);
		DispatchBackgroundWrite(MoveTemp(Data));
		++StaleReAuditedCount;
		return;
	}
	case EAuditAssetType::BehaviorTree:
	{
		UBehaviorTree* BT = Cast<UBehaviorTree>(FAuditLoadGuard::TryLoadAuditableAsset(PackageName));
		if (!BT)
		{
			++StaleFailedCount;
			UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load BehaviorTree %s for re-audit"), *PackageName);
			return;
		}
		FBehaviorTreeAuditData Data = FBehaviorTreeAuditor::GatherData(BT);
		DispatchBackgroundWrite(MoveTemp(Data));
		++StaleReAuditedCount;
		return;
	}
	default:
	{
		for (const auto& Ext : FAuditExtensionRegistry::Get().GetExtensions())
		{
			if (Ext.ReAuditStaleEntry)
			{
				TOptional<FAuditWriteTask> Task = Ext.ReAuditStaleEntry(StaleEntry);
				if (Task.IsSet())
				{
					DispatchBackgroundWriteTask(MoveTemp(*Task));
					++StaleReAuditedCount;
					return;
				}
			}
		}
		++StaleFailedCount;
		UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: No handler for stale asset %s (type %d)"),
			*PackageName, static_cast<int32>(StaleEntry.AssetType));
		return;
	}
	}
}

bool UBlueprintAuditSubsystem::RunStaleProcessingWithProgressDialog()
{
	const int32 Total = StaleEntries.Num();
	if (Total == 0)
	{
		return true;
	}

	const int32 StartIndex = StaleProcessIndex;

	FScopedSlowTask SlowTask(
		static_cast<float>(Total - StartIndex),
		NSLOCTEXT("Fathom", "ReAuditingAssets",
			"Fathom: Re-auditing assets after schema or content update..."));
	SlowTask.MakeDialog(/*bShowCancelButton=*/ true);

	int32 CancelledAt = INDEX_NONE;
	for (int32 i = StartIndex; i < Total; ++i)
	{
		if (SlowTask.ShouldCancel())
		{
			CancelledAt = i;
			break;
		}

		// EnterProgressFrame pumps Slate, which can itself kick off a load. If the
		// editor stops being idle mid-dialog, stop rather than push through: the
		// ticker resumes from StaleProcessIndex once it settles again.
		FString Reason;
		if (!bIdleGateBypassed && !IsSafeToLoadAssetsNow(Reason))
		{
			UE_LOG(LogFathomUELink, Display,
				TEXT("Fathom: Pausing re-audit at %d/%d, %s. Resuming when the editor is idle."),
				i, Total, *Reason);
			EditorIdleSince = 0.0;
			return false;
		}

		const FStaleCheckEntry& Entry = StaleEntries[i];
		SlowTask.EnterProgressFrame(1.0f, FText::Format(
			NSLOCTEXT("Fathom", "ReAuditingAssetFmt",
				"Auditing {0} ({1}/{2})\n"
				"Fathom: one-time re-audit after an audit-format update.\n"
				"This won't run on every editor launch."),
			FText::FromString(FPackageName::GetShortName(Entry.PackageName)),
			FText::AsNumber(i + 1),
			FText::AsNumber(Total)));

		ProcessSingleStaleEntry(Entry);
		StaleProcessIndex = i + 1;

		if (++AssetsSinceGC >= GCInterval)
		{
			if (!IsGarbageCollecting())
			{
				CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
			}
			AssetsSinceGC = 0;
		}
	}

	if (CancelledAt != INDEX_NONE)
	{
		UE_LOG(LogFathomUELink, Warning,
			TEXT("Fathom: Re-audit cancelled by user at %d/%d. Remaining assets will be re-checked on next editor launch."),
			CancelledAt, Total);
	}

	return true;
}

void UBlueprintAuditSubsystem::DispatchBackgroundWrite(FBlueprintAuditData&& Data)
{
	const FString PackageName = Data.PackageName;
	const FString OutputPath = Data.OutputPath;

	// Add to in-flight set (under lock)
	{
		FScopeLock Lock(&InFlightLock);
		InFlightPackages.Add(PackageName);
	}

	CleanupCompletedFutures();

	// Capture Data by move, PackageName/OutputPath by copy for the lambda
	TFuture<void> Future = Async(EAsyncExecution::ThreadPool,
		[this, MovedData = MoveTemp(Data), PackageName, OutputPath]()
		{
			const FString Markdown = FBlueprintAuditor::SerializeToMarkdown(MovedData);
			FBlueprintAuditor::WriteAuditFile(Markdown, OutputPath);

			// Remove from in-flight set
			FScopeLock Lock(&InFlightLock);
			InFlightPackages.Remove(PackageName);
		});

	PendingFutures.Add(MoveTemp(Future));
}

void UBlueprintAuditSubsystem::DispatchBackgroundWrite(FDataTableAuditData&& Data)
{
	const FString PackageName = Data.PackageName;
	const FString OutputPath = Data.OutputPath;

	{
		FScopeLock Lock(&InFlightLock);
		InFlightPackages.Add(PackageName);
	}

	CleanupCompletedFutures();

	TFuture<void> Future = Async(EAsyncExecution::ThreadPool,
		[this, MovedData = MoveTemp(Data), PackageName, OutputPath]()
		{
			const FString Markdown = FBlueprintAuditor::SerializeDataTableToMarkdown(MovedData);
			FBlueprintAuditor::WriteAuditFile(Markdown, OutputPath);

			FScopeLock Lock(&InFlightLock);
			InFlightPackages.Remove(PackageName);
		});

	PendingFutures.Add(MoveTemp(Future));
}

void UBlueprintAuditSubsystem::DispatchBackgroundWrite(FDataAssetAuditData&& Data)
{
	const FString PackageName = Data.PackageName;
	const FString OutputPath = Data.OutputPath;

	{
		FScopeLock Lock(&InFlightLock);
		InFlightPackages.Add(PackageName);
	}

	CleanupCompletedFutures();

	TFuture<void> Future = Async(EAsyncExecution::ThreadPool,
		[this, MovedData = MoveTemp(Data), PackageName, OutputPath]()
		{
			const FString Markdown = FBlueprintAuditor::SerializeDataAssetToMarkdown(MovedData);
			FBlueprintAuditor::WriteAuditFile(Markdown, OutputPath);

			FScopeLock Lock(&InFlightLock);
			InFlightPackages.Remove(PackageName);
		});

	PendingFutures.Add(MoveTemp(Future));
}

void UBlueprintAuditSubsystem::DispatchBackgroundWrite(FUserDefinedStructAuditData&& Data)
{
	const FString PackageName = Data.PackageName;
	const FString OutputPath = Data.OutputPath;

	{
		FScopeLock Lock(&InFlightLock);
		InFlightPackages.Add(PackageName);
	}

	CleanupCompletedFutures();

	TFuture<void> Future = Async(EAsyncExecution::ThreadPool,
		[this, MovedData = MoveTemp(Data), PackageName, OutputPath]()
		{
			const FString Markdown = FBlueprintAuditor::SerializeUserDefinedStructToMarkdown(MovedData);
			FBlueprintAuditor::WriteAuditFile(Markdown, OutputPath);

			FScopeLock Lock(&InFlightLock);
			InFlightPackages.Remove(PackageName);
		});

	PendingFutures.Add(MoveTemp(Future));
}

void UBlueprintAuditSubsystem::DispatchBackgroundWrite(FControlRigAuditData&& Data)
{
	const FString PackageName = Data.PackageName;
	const FString OutputPath = Data.OutputPath;

	{
		FScopeLock Lock(&InFlightLock);
		InFlightPackages.Add(PackageName);
	}

	CleanupCompletedFutures();

	TFuture<void> Future = Async(EAsyncExecution::ThreadPool,
		[this, MovedData = MoveTemp(Data), PackageName, OutputPath]()
		{
			const FString Markdown = FBlueprintAuditor::SerializeControlRigToMarkdown(MovedData);
			FBlueprintAuditor::WriteAuditFile(Markdown, OutputPath);

			FScopeLock Lock(&InFlightLock);
			InFlightPackages.Remove(PackageName);
		});

	PendingFutures.Add(MoveTemp(Future));
}

void UBlueprintAuditSubsystem::DispatchBackgroundWrite(FMaterialAuditData&& Data)
{
	const FString PackageName = Data.PackageName;
	const FString OutputPath = Data.OutputPath;

	{
		FScopeLock Lock(&InFlightLock);
		InFlightPackages.Add(PackageName);
	}

	CleanupCompletedFutures();

	TFuture<void> Future = Async(EAsyncExecution::ThreadPool,
		[this, MovedData = MoveTemp(Data), PackageName, OutputPath]()
		{
			const FString Markdown = FMaterialAuditor::SerializeToMarkdown(MovedData);
			FBlueprintAuditor::WriteAuditFile(Markdown, OutputPath);

			FScopeLock Lock(&InFlightLock);
			InFlightPackages.Remove(PackageName);
		});

	PendingFutures.Add(MoveTemp(Future));
}

void UBlueprintAuditSubsystem::DispatchBackgroundWrite(FBehaviorTreeAuditData&& Data)
{
	const FString PackageName = Data.PackageName;
	const FString OutputPath = Data.OutputPath;

	{
		FScopeLock Lock(&InFlightLock);
		InFlightPackages.Add(PackageName);
	}

	CleanupCompletedFutures();

	TFuture<void> Future = Async(EAsyncExecution::ThreadPool,
		[this, MovedData = MoveTemp(Data), PackageName, OutputPath]()
		{
			const FString Markdown = FBehaviorTreeAuditor::SerializeToMarkdown(MovedData);
			FBlueprintAuditor::WriteAuditFile(Markdown, OutputPath);

			FScopeLock Lock(&InFlightLock);
			InFlightPackages.Remove(PackageName);
		});

	PendingFutures.Add(MoveTemp(Future));
}

void UBlueprintAuditSubsystem::DispatchBackgroundWriteTask(FAuditWriteTask&& Task)
{
	if (!Task.Execute)
	{
		return;
	}

	const FString PackageName = Task.PackageName;

	{
		FScopeLock Lock(&InFlightLock);
		InFlightPackages.Add(PackageName);
	}

	CleanupCompletedFutures();

	TFuture<void> Future = Async(EAsyncExecution::ThreadPool,
		[this, MovedTask = MoveTemp(Task), PackageName]()
		{
			MovedTask.Execute();

			FScopeLock Lock(&InFlightLock);
			InFlightPackages.Remove(PackageName);
		});

	PendingFutures.Add(MoveTemp(Future));
}

void UBlueprintAuditSubsystem::CleanupCompletedFutures()
{
	PendingFutures.RemoveAll([](const TFuture<void>& F)
	{
		return F.IsReady();
	});
}

void UBlueprintAuditSubsystem::SweepOrphanedAuditFilesInDir(const FString& BaseDir)
{
	TArray<FString> AuditFiles;
	IFileManager::Get().FindFilesRecursive(AuditFiles, *BaseDir, TEXT("*.md"), true, false);

	if (AuditFiles.IsEmpty())
	{
		return;
	}

	IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();

	int32 SweptCount = 0;
	for (const FString& AuditFile : AuditFiles)
	{
		FString RelPath = AuditFile;
		if (!RelPath.StartsWith(BaseDir))
		{
			continue;
		}
		RelPath.RightChopInline(BaseDir.Len());

		if (RelPath.StartsWith(TEXT("/")) || RelPath.StartsWith(TEXT("\\")))
		{
			RelPath.RightChopInline(1);
		}

		if (RelPath.EndsWith(TEXT(".md")))
		{
			RelPath.LeftChopInline(3);
		}

		RelPath.ReplaceInline(TEXT("\\"), TEXT("/"));

		const FString PackageName = FAuditFileUtils::PackageNameFromRelativeAuditPath(RelPath);
		if (PackageName.IsEmpty())
		{
			continue;
		}

		// Audit policy may have changed since this file was written (e.g. external
		// actors/objects are no longer auditable). Drop anything that no longer
		// belongs, regardless of whether the underlying asset still exists.
		if (!FAuditFileUtils::IsAuditablePackage(PackageName))
		{
			FBlueprintAuditor::DeleteAuditFile(AuditFile);
			++SweptCount;
			continue;
		}

		TArray<FAssetData> Assets;
		AssetRegistry.GetAssetsByPackageName(FName(*PackageName), Assets, true);
		if (Assets.IsEmpty())
		{
			FBlueprintAuditor::DeleteAuditFile(AuditFile);
			++SweptCount;
		}
	}

	if (SweptCount > 0)
	{
		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Swept %d orphaned audit file(s) from %s"), SweptCount, *BaseDir);
	}
}

void UBlueprintAuditSubsystem::SweepOrphanedAuditFiles()
{
	SweepOrphanedAuditFilesInDir(FBlueprintAuditor::GetAuditBaseDir());
}
