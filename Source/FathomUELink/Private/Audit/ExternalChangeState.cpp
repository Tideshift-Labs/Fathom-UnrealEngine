#include "Audit/ExternalChangeState.h"

#include "FathomUELinkModule.h"
#include "Audit/AuditExtensionRegistry.h"
#include "Audit/AuditPackageRead.h"
#include "BehaviorTree/BehaviorTree.h"
#include "BehaviorTree/BlackboardData.h"
#include "Engine/Blueprint.h"
#include "Engine/DataAsset.h"
#include "Engine/DataTable.h"
#include "Engine/UserDefinedEnum.h"
#include "HAL/IConsoleManager.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialInterface.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Misc/Paths.h"
#include "StructUtils/UserDefinedStruct.h"
#include "UObject/LinkerLoad.h"
#include "UObject/Package.h"
#include "UObject/PackageResourceManager.h"
#include "UObject/UObjectIterator.h"

const TCHAR* LexToString(EReauditDeferReason Reason)
{
	switch (Reason)
	{
	case EReauditDeferReason::Changed:         return TEXT("changed");
	case EReauditDeferReason::Unverifiable:    return TEXT("unverifiable");
	case EReauditDeferReason::DependencyDirty: return TEXT("dependency-dirty");
	default:                                   return TEXT("unknown");
	}
}

namespace
{
	bool HasKnownStat(const FAuditFileStat& Stat)
	{
		return Stat.Size >= 0;
	}

	bool StatMatches(const FAuditFileStat& Recorded, const TOptional<FAuditFileStat>& Current)
	{
		return HasKnownStat(Recorded) && Current.IsSet() && Recorded == *Current;
	}

	FLoadWitness MakeRecord(UPackage* Package, const TOptional<FAuditFileStat>& Stat, const FIoHash& SavedHash, const FLinkerLoad* Linker)
	{
		FLoadWitness Record;
		Record.Package = Package;
		if (Stat.IsSet())
		{
			Record.Stat = *Stat;
		}
		Record.SavedHash = SavedHash;
		Record.Linker = Linker;
		return Record;
	}

	/** The record under Name if it belongs to this exact UPackage, not a dead one of the same name. */
	template <typename TMapType>
	auto FindLive(TMapType& Map, const UPackage* Package) -> decltype(Map.Find(FName()))
	{
		auto* Record = Map.Find(Package->GetFName());
		return Record != nullptr && Record->Package.Get() == Package ? Record : nullptr;
	}
}

bool AuditIdentity::ClauseA(const FIdentityFacts& Facts)
{
	return Facts.Record != nullptr
		&& Facts.DiskSummary != nullptr
		&& Facts.DiskSummary->HasContentHash()
		&& !Facts.Record->SavedHash.IsZero()
		&& Facts.Record->SavedHash == Facts.DiskSummary->SavedHash;
}

bool AuditIdentity::ClauseBEntry(const FIdentityFacts& Facts)
{
	return ClauseBDependency(Facts)
		&& Facts.DiskSummary != nullptr
		&& Facts.DiskSummary->bValid
		&& Facts.Record->SavedHash == Facts.DiskSummary->SavedHash;
}

bool AuditIdentity::ClauseBDependency(const FIdentityFacts& Facts)
{
	return Facts.Record != nullptr
		&& Facts.bPostInitWitness
		&& StatMatches(Facts.Record->Stat, Facts.CurrentStat)
		&& !Facts.Record->SavedHash.IsZero()
		&& Facts.Record->SavedHash == Facts.InMemorySavedHash;
}

bool AuditIdentity::ClauseC(const FIdentityFacts& Facts)
{
	return Facts.Record != nullptr
		&& Facts.bOpenLoaderLocksFile
		&& Facts.CurrentLinker != nullptr
		&& Facts.CurrentLinker == Facts.Record->Linker
		&& Facts.bCurrentLinkerHasLoader
		&& Facts.Record->SavedHash == Facts.InMemorySavedHash;
}

AuditIdentity::EVerdict AuditIdentity::Evaluate(const FIdentityFacts& Facts, bool bDependency)
{
	if (Facts.Record == nullptr)
	{
		return EVerdict::Unverifiable;
	}

	// (a) and (b) compare recorded values, so a relink that differed, which
	// never refreshes the record, already fails them; it is checked up front
	// because (c) and the in-memory hash would not notice.
	if (!Facts.Record->bRelinked)
	{
		if (ClauseC(Facts) || (bDependency ? ClauseBDependency(Facts) : ClauseBEntry(Facts)))
		{
			return EVerdict::Verified;
		}
		if (Facts.DiskSummary == nullptr)
		{
			return EVerdict::NeedsSummary;
		}
		if (ClauseA(Facts))
		{
			return EVerdict::Verified;
		}
	}
	else if (Facts.DiskSummary == nullptr)
	{
		// Only to tell changed from unverifiable.
		return EVerdict::NeedsSummary;
	}

	// A different saved hash means the file was saved again since the
	// resident copy was loaded, whichever kind of hash each one is.
	const bool bDiskDiffers = Facts.DiskSummary->bValid
		&& !Facts.Record->SavedHash.IsZero()
		&& Facts.DiskSummary->SavedHash != Facts.Record->SavedHash;
	return bDiskDiffers ? EVerdict::Changed : EVerdict::Unverifiable;
}

bool AuditIdentity::OpenLoaderLocksFile()
{
#if PLATFORM_WINDOWS
	// Set, every open shares delete, so an external tool can replace a file
	// under an attached loader. Absent on 5.5 and 5.6.
	if (const IConsoleVariable* AllowDelete = IConsoleManager::Get().FindConsoleVariable(TEXT("file.allowdeleteopenfiles")))
	{
		if (AllowDelete->GetBool())
		{
			return false;
		}
	}
	// The EditorDomain loader reads its own cached copy, not the workspace file.
	if (IsEditorDomainEnabled() >= EEditorDomainEnabled::PackageResourceManager)
	{
		return false;
	}
	return true;
#else
	// Other platforms let a file be replaced while it is open.
	return false;
#endif
}

FString AuditIdentity::GetPackageFilePath(const UPackage* Package)
{
	if (Package == nullptr)
	{
		return FString();
	}

	const FPackagePath& Loaded = Package->GetLoadedPath();
	if (!Loaded.IsEmpty() && Loaded.GetHeaderExtension() != EPackageExtension::Unspecified)
	{
		const FString Path = Loaded.GetLocalFullPath();
		if (!Path.IsEmpty())
		{
			return FPaths::ConvertRelativePathToFull(Path);
		}
	}

	// Never loaded from or saved to a file this session: where it would load from.
	FString Path;
	if (FPackageName::TryConvertLongPackageNameToFilename(Package->GetName(), Path, FPackageName::GetAssetPackageExtension()))
	{
		return FPaths::ConvertRelativePathToFull(Path);
	}
	return FString();
}

FExternalChangeState::FExternalChangeState(TArray<const UClass*> InWitnessClasses, bool bInIncludeExtensionClasses)
	: WitnessClasses(MoveTemp(InWitnessClasses))
	, bIncludeExtensionClasses(bInIncludeExtensionClasses)
{
	WitnessClasses.Remove(nullptr);
}

TArray<const UClass*> FExternalChangeState::GetCoreWitnessClasses()
{
	return {
		// Audited. Control Rig Blueprints are Blueprints; StateTree is a DataAsset.
		UBlueprint::StaticClass(),
		UDataAsset::StaticClass(),
		UDataTable::StaticClass(),
		UUserDefinedStruct::StaticClass(),
		UMaterialInterface::StaticClass(),
		UBehaviorTree::StaticClass(),
		// Read across packages by the auditors or at load time.
		UUserDefinedEnum::StaticClass(),
		UMaterialFunctionInterface::StaticClass(),
		UBlackboardData::StaticClass(),
	};
}

bool FExternalChangeState::IsWitnessClass(const UClass* Class) const
{
	if (Class == nullptr)
	{
		return false;
	}
	for (const UClass* WitnessClass : WitnessClasses)
	{
		if (Class->IsChildOf(WitnessClass))
		{
			return true;
		}
	}
	if (bIncludeExtensionClasses)
	{
		for (const FAuditExtensionRegistry::FExtension& Ext : FAuditExtensionRegistry::Get().GetExtensions())
		{
			for (const UClass* WitnessClass : Ext.WitnessClasses)
			{
				if (Class->IsChildOf(WitnessClass))
				{
					return true;
				}
			}
		}
	}
	return false;
}

UObject* FExternalChangeState::FindWitnessAsset(const UPackage* Package) const
{
	if (Package == nullptr)
	{
		return nullptr;
	}
	UObject* Primary = Package->FindAssetInPackage();
	return Primary != nullptr && IsWitnessClass(Primary->GetClass()) ? Primary : nullptr;
}

void FExternalChangeState::TakeSnapshot()
{
	const double StartTime = FPlatformTime::Seconds();
	for (TObjectIterator<UPackage> It; It; ++It)
	{
		UPackage* Package = *It;
		if (FindWitnessAsset(Package) == nullptr)
		{
			continue;
		}
		RecordSnapshot(Package, FAuditFileStat::Read(AuditIdentity::GetPackageFilePath(Package)),
			Package->GetSavedHash(), FLinkerLoad::FindExistingLinkerForPackage(Package));
	}
	UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Recorded %d resident package(s) as the pre-init snapshot in %.3fs"),
		Snapshot.Num(), FPlatformTime::Seconds() - StartTime);
}

void FExternalChangeState::HandleEndLoad(TConstArrayView<UPackage*> Packages)
{
	for (UPackage* Package : Packages)
	{
		if (FindWitnessAsset(Package) == nullptr)
		{
			continue;
		}
		RecordEndLoad(Package, FAuditFileStat::Read(AuditIdentity::GetPackageFilePath(Package)),
			Package->GetSavedHash(), FLinkerLoad::FindExistingLinkerForPackage(Package));
	}
}

void FExternalChangeState::HandleLoadedPathSave(UPackage* Package, const FString& FileName)
{
	if (FindWitnessAsset(Package) == nullptr)
	{
		return;
	}
	RecordLoadedPathSave(Package, FAuditFileStat::Read(FPaths::ConvertRelativePathToFull(FileName)),
		Package->GetSavedHash(), FLinkerLoad::FindExistingLinkerForPackage(Package));
}

void FExternalChangeState::RecordSnapshot(UPackage* Package, const TOptional<FAuditFileStat>& Stat, const FIoHash& SavedHash, const FLinkerLoad* Linker)
{
	if (Package != nullptr)
	{
		Snapshot.Add(Package->GetFName(), MakeRecord(Package, Stat, SavedHash, Linker));
	}
}

void FExternalChangeState::RecordEndLoad(UPackage* Package, const TOptional<FAuditFileStat>& Stat, const FIoHash& SavedHash, const FLinkerLoad* Linker)
{
	if (Package == nullptr)
	{
		return;
	}
	if (bCapturing)
	{
		Captured.Add(Package);
	}

	if (FLoadWitness* Witness = FindLive(Witnesses, Package))
	{
		// A relink re-stamps the saved hash from the file without reserializing
		// the loaded exports, so it is benign only if the file is the same one.
		if (StatMatches(Witness->Stat, Stat) && Witness->SavedHash == SavedHash)
		{
			Witness->Linker = Linker;
		}
		else if (!Witness->bRelinked)
		{
			Witness->bRelinked = true;
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: %s was relinked to a file that may differ; its resident copy is unverifiable"),
				*Package->GetName());
		}
		return;
	}

	// Ended loading again after Initialize: relinked, and its snapshot stat says
	// nothing about the file its exports came from.
	if (FLoadWitness* SnapshotRecord = FindLive(Snapshot, Package))
	{
		SnapshotRecord->bRelinked = true;
		return;
	}

	Witnesses.Add(Package->GetFName(), MakeRecord(Package, Stat, SavedHash, Linker));
}

void FExternalChangeState::RecordLoadedPathSave(UPackage* Package, const TOptional<FAuditFileStat>& Stat, const FIoHash& SavedHash, const FLinkerLoad* Linker)
{
	if (Package != nullptr)
	{
		// The saved file now holds exactly the resident content.
		Witnesses.Add(Package->GetFName(), MakeRecord(Package, Stat, SavedHash, Linker));
	}
}

void FExternalChangeState::MarkRelinked(const UPackage* Package)
{
	if (Package == nullptr)
	{
		return;
	}
	if (FLoadWitness* Witness = FindLive(Witnesses, Package))
	{
		Witness->bRelinked = true;
	}
	else if (FLoadWitness* SnapshotRecord = FindLive(Snapshot, Package))
	{
		SnapshotRecord->bRelinked = true;
	}
}

FWitnessLookup FExternalChangeState::FindRecord(const UPackage* Package) const
{
	FWitnessLookup Lookup;
	if (Package == nullptr)
	{
		return Lookup;
	}
	if (const FLoadWitness* Witness = FindLive(Witnesses, Package))
	{
		Lookup.Record = Witness;
		Lookup.bPostInit = true;
	}
	else if (const FLoadWitness* SnapshotRecord = FindLive(Snapshot, Package))
	{
		Lookup.Record = SnapshotRecord;
	}
	return Lookup;
}

FIdentityFacts FExternalChangeState::MakeFacts(UPackage* Package, const TOptional<FAuditFileStat>& CurrentStat,
	const FAuditPackageSummary* DiskSummary, bool bOpenLoaderLocksFile) const
{
	FIdentityFacts Facts;
	const FWitnessLookup Lookup = FindRecord(Package);
	Facts.Record = Lookup.Record;
	Facts.bPostInitWitness = Lookup.bPostInit;
	Facts.CurrentStat = CurrentStat;
	Facts.DiskSummary = DiskSummary;
	Facts.bOpenLoaderLocksFile = bOpenLoaderLocksFile;
	if (Package != nullptr)
	{
		Facts.InMemorySavedHash = Package->GetSavedHash();
		const FLinkerLoad* Linker = FLinkerLoad::FindExistingLinkerForPackage(Package);
		Facts.CurrentLinker = Linker;
		Facts.bCurrentLinkerHasLoader = Linker != nullptr && Linker->HasLoader();
	}
	return Facts;
}

void FExternalChangeState::BeginCapture()
{
	ensureMsgf(!bCapturing, TEXT("Fathom: nested end-load capture"));
	bCapturing = true;
	Captured.Reset();
}

TArray<TWeakObjectPtr<UPackage>> FExternalChangeState::EndCapture()
{
	bCapturing = false;
	TArray<TWeakObjectPtr<UPackage>> Result;
	Result.Reserve(Captured.Num());
	for (const TWeakObjectPtr<UPackage>& Package : Captured)
	{
		Result.AddUnique(Package);
	}
	Captured.Reset();
	return Result;
}

bool FExternalChangeState::QualifiesForLoaderReset(const UPackage* Package) const
{
	return Package != nullptr
		&& FLinkerLoad::FindExistingLinkerForPackage(Package) != nullptr
		&& Package->IsFullyLoaded()
		&& FindWitnessAsset(Package) != nullptr;
}

void FExternalChangeState::RecordDeferral(FName Package, const FDeferral& Deferral)
{
	Deferrals.Add(Package, Deferral);
}

void FExternalChangeState::ClearDeferral(FName Package)
{
	Deferrals.Remove(Package);
}

const FDeferral* FExternalChangeState::FindDeferral(FName Package) const
{
	return Deferrals.Find(Package);
}

int32 FExternalChangeState::NoteRetry(FName Package)
{
	return ++RetryCounts.FindOrAdd(Package);
}

void FExternalChangeState::ClearRetries(FName Package)
{
	RetryCounts.Remove(Package);
}

int32 FExternalChangeState::GetRetryCount(FName Package) const
{
	const int32* Count = RetryCounts.Find(Package);
	return Count != nullptr ? *Count : 0;
}
