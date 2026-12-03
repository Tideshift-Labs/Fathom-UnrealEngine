#include "FathomUELinkStateTreeModule.h"

#include "FathomUELinkModule.h"
#include "Misc/EngineVersionComparison.h"

// See StateTreeAuditor.cpp for why the auditor is 5.6+. On older engines this
// module still produces a DLL (TryLoadModulesForPlugin errors if any module in
// the .uplugin is missing, which would take down the whole plugin) but registers
// no extension, so nothing else in Fathom is affected.
#define FATHOM_STATETREE_AUDIT_SUPPORTED (!UE_VERSION_OLDER_THAN(5, 6, 0))

#if FATHOM_STATETREE_AUDIT_SUPPORTED

#include "StateTreeAuditor.h"
#include "StateTree.h"
#include "Audit/AuditExtensionRegistry.h"
#include "Audit/AuditFileUtils.h"
#include "Audit/AuditLoadGuard.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "BlueprintAuditSubsystem.h"

static constexpr int32 GCInterval = 50;

#endif // FATHOM_STATETREE_AUDIT_SUPPORTED

void FFathomUELinkStateTreeModule::StartupModule()
{
#if !FATHOM_STATETREE_AUDIT_SUPPORTED
	UE_LOG(LogFathomUELink, Log,
		TEXT("Fathom: StateTree auditing requires UE 5.6 or newer. StateTree assets will not be audited on this engine."));
#else
	UE_LOG(LogFathomUELink, Log, TEXT("Fathom: FathomUELinkStateTree module loaded, registering StateTree auditor."));

	FAuditExtensionRegistry::FExtension Ext;
	Ext.Name = TEXT("StateTree");

	// --- BatchAudit: commandlet batch scan ---
	Ext.BatchAudit = [](IAssetRegistry& AssetRegistry, int32& OutSuccess, int32& OutFail, int32& OutSkip)
	{
		TArray<FAssetData> AllStateTrees;
		AssetRegistry.GetAssetsByClass(UStateTree::StaticClass()->GetClassPathName(), AllStateTrees, false);

		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Auditing %d StateTree(s)..."), AllStateTrees.Num());

		int32 AssetsSinceGC = 0;
		for (const FAssetData& Asset : AllStateTrees)
		{
			if (!Asset.PackageName.ToString().StartsWith(TEXT("/Game/")))
			{
				++OutSkip;
				continue;
			}

			bool bSkipped = false;
			const UStateTree* ST = Cast<UStateTree>(FAuditLoadGuard::TryLoadAuditableAsset(Asset, &bSkipped));
			if (bSkipped)
			{
				++OutSkip;
				continue;
			}
			if (!ST)
			{
				++OutFail;
				UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load StateTree %s"), *Asset.PackageName.ToString());
				continue;
			}

			FStateTreeAuditData Data = FStateTreeAuditor::GatherData(ST);
			const FString Markdown = FStateTreeAuditor::SerializeToMarkdown(Data);
			if (FAuditFileUtils::WriteAuditFile(Markdown, Data.OutputPath))
			{
				++OutSuccess;
			}
			else
			{
				++OutFail;
			}

			if (++AssetsSinceGC >= GCInterval)
			{
				CollectGarbage(RF_NoFlags);
				AssetsSinceGC = 0;
			}
		}
	};

	// --- TryAuditSavedObject: on-save handler ---
	Ext.TryAuditSavedObject = [](UObject* Object) -> TOptional<FAuditWriteTask>
	{
		const UStateTree* ST = Cast<UStateTree>(Object);
		if (!ST)
		{
			return {};
		}

		// Gather on game thread
		FStateTreeAuditData Data = FStateTreeAuditor::GatherData(ST);

		FAuditWriteTask Task;
		Task.PackageName = FName(*Data.PackageName);
		Task.OutputPath = Data.OutputPath;
		Task.Serialize = [MovedData = MoveTemp(Data)]()
		{
			return FStateTreeAuditor::SerializeToMarkdown(MovedData);
		};

		return Task;
	};

	// --- GatherStaleCheckCandidates: StateTrees for the stale check ---
	Ext.GatherStaleCheckCandidates = [](IAssetRegistry& AssetRegistry, TArray<FAssetData>& OutCandidates)
	{
		TArray<FAssetData> AllStateTrees;
		AssetRegistry.GetAssetsByClass(UStateTree::StaticClass()->GetClassPathName(), AllStateTrees, false);
		OutCandidates.Append(MoveTemp(AllStateTrees));
	};

	// --- MakeStaleCheckEntry: classify a StateTree for the stale check ---
	Ext.MakeStaleCheckEntry = [](const FAssetData& Asset, FStaleCheckEntry& OutEntry) -> bool
	{
		// Exact class, matching GatherStaleCheckCandidates.
		if (Asset.AssetClassPath != UStateTree::StaticClass()->GetClassPathName()
			|| !Asset.PackageName.ToString().StartsWith(TEXT("/Game/")))
		{
			return false;
		}
		OutEntry = FStaleCheckEntry::FromAsset(Asset, EAuditAssetType::StateTree);
		return true;
	};

	// --- ReAuditStaleEntry: re-audit a stale StateTree ---
	Ext.ReAuditStaleEntry = [](const FStaleCheckEntry& StaleEntry) -> TOptional<FAuditWriteTask>
	{
		if (StaleEntry.AssetType != EAuditAssetType::StateTree)
		{
			return {};
		}

		UStateTree* ST = Cast<UStateTree>(FAuditLoadGuard::TryLoadAuditableAsset(StaleEntry.Asset));
		if (!ST)
		{
			UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load StateTree %s for re-audit"), *StaleEntry.PackageName);
			return {};
		}

		FStateTreeAuditData Data = FStateTreeAuditor::GatherData(ST);

		FAuditWriteTask Task;
		Task.PackageName = FName(*Data.PackageName);
		Task.OutputPath = Data.OutputPath;
		Task.Serialize = [MovedData = MoveTemp(Data)]()
		{
			return FStateTreeAuditor::SerializeToMarkdown(MovedData);
		};

		return Task;
	};

	// --- IsHandledAsset: asset type check for delete/rename ---
	Ext.IsHandledAsset = [](const FAssetData& AssetData) -> bool
	{
		return AssetData.IsInstanceOf(UStateTree::StaticClass());
	};

	// StateTrees reference other StateTrees as linked assets.
	Ext.WitnessClasses = { UStateTree::StaticClass() };

	FAuditExtensionRegistry::Get().RegisterExtension(MoveTemp(Ext));
#endif // FATHOM_STATETREE_AUDIT_SUPPORTED
}

void FFathomUELinkStateTreeModule::ShutdownModule()
{
#if FATHOM_STATETREE_AUDIT_SUPPORTED
	FAuditExtensionRegistry::Get().UnregisterExtension(TEXT("StateTree"));
#endif
	UE_LOG(LogFathomUELink, Log, TEXT("Fathom: FathomUELinkStateTree module unloaded."));
}

IMPLEMENT_MODULE(FFathomUELinkStateTreeModule, FathomUELinkStateTree)
