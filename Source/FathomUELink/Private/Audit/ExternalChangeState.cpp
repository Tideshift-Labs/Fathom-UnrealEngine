#include "Audit/ExternalChangeState.h"

#include "FathomUELinkModule.h"
#include "Audit/AuditExtensionRegistry.h"
#include "Audit/AuditPackageRead.h"
#include "Algo/AnyOf.h"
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

	/**
	 * The linker reads FilePath. A linker without an extension-specified path
	 * cannot be matched to a file, so it does not count.
	 */
	bool LinkerReadsFile(const FLinkerLoad* Linker, const FString& FilePath)
	{
		if (Linker == nullptr || FilePath.IsEmpty())
		{
			return false;
		}
		const FPackagePath& LinkerPath = Linker->GetPackagePath();
		if (LinkerPath.IsEmpty() || LinkerPath.GetHeaderExtension() == EPackageExtension::Unspecified)
		{
			return false;
		}
		const FString LinkerFile = LinkerPath.GetLocalFullPath();
		return !LinkerFile.IsEmpty() && FPaths::IsSamePath(LinkerFile, FilePath);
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
		&& Facts.bCurrentLinkerMatchesFile
		&& Facts.bCurrentLinkerHasLoader
		&& Facts.Record->SavedHash == Facts.InMemorySavedHash;
}

bool AuditIdentity::DiskProvesChange(const FIdentityFacts& Facts)
{
	// A different saved hash means the file was saved again since the
	// resident copy was loaded, whichever kind of hash each one is.
	return Facts.Record != nullptr
		&& Facts.DiskSummary != nullptr
		&& Facts.DiskSummary->bValid
		&& !Facts.Record->SavedHash.IsZero()
		&& Facts.DiskSummary->SavedHash != Facts.Record->SavedHash;
}

AuditIdentity::EVerdict AuditIdentity::Evaluate(const FIdentityFacts& Facts, bool bDependency)
{
	if (Facts.Record == nullptr)
	{
		return EVerdict::Unverifiable;
	}
	// Evidence on disk wins over any clause's premise.
	if (DiskProvesChange(Facts))
	{
		return EVerdict::Changed;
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

	return EVerdict::Unverifiable;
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
	if (!IsValid(Package))
	{
		return nullptr;
	}
	UObject* Primary = Package->FindAssetInPackage();
	return IsValid(Primary) && IsWitnessClass(Primary->GetClass()) ? Primary : nullptr;
}

void FExternalChangeState::TakeSnapshot()
{
	const double StartTime = FPlatformTime::Seconds();
	for (TObjectIterator<UPackage> It; It; ++It)
	{
		UPackage* Package = *It;
		// Never end-loaded: created in memory, or still loading. Its first
		// end-load makes a fresh witness instead.
		if (!Package->GetHasBeenEndLoaded() || FindWitnessAsset(Package) == nullptr)
		{
			continue;
		}
		RecordSnapshot(Package, Package->GetSavedHash(), FLinkerLoad::FindExistingLinkerForPackage(Package));
	}

	// The extension classes registered so far are covered.
	SnapshottedExtensionGeneration = FAuditExtensionRegistry::Get().GetGeneration();
	for (const FAuditExtensionRegistry::FExtension& Ext : FAuditExtensionRegistry::Get().GetExtensions())
	{
		SnapshottedExtensionClasses.Append(Ext.WitnessClasses);
	}

	UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Recorded %d resident package(s) as the pre-init snapshot in %.3fs"),
		Snapshot.Num(), FPlatformTime::Seconds() - StartTime);
}

void FExternalChangeState::SnapshotLateExtensionClasses(TConstArrayView<UPackage*> EndingLoad)
{
	const FAuditExtensionRegistry& Registry = FAuditExtensionRegistry::Get();
	if (!bIncludeExtensionClasses || Registry.GetGeneration() == SnapshottedExtensionGeneration)
	{
		return;
	}
	SnapshottedExtensionGeneration = Registry.GetGeneration();

	TArray<const UClass*> NewClasses;
	for (const FAuditExtensionRegistry::FExtension& Ext : Registry.GetExtensions())
	{
		for (const UClass* Class : Ext.WitnessClasses)
		{
			bool bAlreadyCovered = false;
			SnapshottedExtensionClasses.Add(Class, &bAlreadyCovered);
			if (!bAlreadyCovered)
			{
				NewClasses.Add(Class);
			}
		}
	}
	if (NewClasses.IsEmpty())
	{
		return;
	}

	// Their packages ended loading while the class was not witnessed. They are
	// recorded as the snapshot would have recorded them; the window between
	// Initialize and the registration joins the pre-init residual.
	int32 Added = 0;
	for (TObjectIterator<UPackage> It; It; ++It)
	{
		UPackage* Package = *It;
		if ((!Package->GetHasBeenEndLoaded() && !EndingLoad.Contains(Package)) || FindRecord(Package).Record != nullptr)
		{
			continue;
		}
		const UObject* Primary = IsValid(Package) ? Package->FindAssetInPackage() : nullptr;
		if (!IsValid(Primary) || !Algo::AnyOf(NewClasses, [Primary](const UClass* Class) { return Primary->IsA(Class); }))
		{
			continue;
		}
		RecordSnapshot(Package, Package->GetSavedHash(), FLinkerLoad::FindExistingLinkerForPackage(Package));
		++Added;
	}
	UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Recorded %d resident package(s) of newly registered witness classes"), Added);
}

void FExternalChangeState::HandleEndLoad(TConstArrayView<UPackage*> Packages)
{
	// A registration that slipped past the registry callback: this batch's packages
	// of a newly covered class are snapshotted too, so their end-load below
	// marks them relinked instead of making a fresh witness.
	SnapshotLateExtensionClasses(Packages);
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
	// IsUpdatingLoadedPath only needs a mounted target, and ResetLoadersForSave
	// keeps a linker whose path differs, so a linker can survive a save to
	// another file. It then vouches for nothing about the saved one.
	const FString SavedFile = FPaths::ConvertRelativePathToFull(FileName);
	const FLinkerLoad* Linker = FLinkerLoad::FindExistingLinkerForPackage(Package);
	if (!LinkerReadsFile(Linker, SavedFile))
	{
		Linker = nullptr;
	}
	RecordLoadedPathSave(Package, FAuditFileStat::Read(SavedFile), Package->GetSavedHash(), Linker);
}

void FExternalChangeState::RecordSnapshot(UPackage* Package, const FIoHash& SavedHash, const FLinkerLoad* Linker)
{
	if (Package != nullptr)
	{
		Snapshot.Add(Package->GetFName(), MakeRecord(Package, TOptional<FAuditFileStat>(), SavedHash, Linker));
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
		// A relinked record stays so until a save: a later match proves nothing
		// about the exports it already holds.
		if (!Witness->bRelinked && StatMatches(Witness->Stat, Stat) && Witness->SavedHash == SavedHash)
		{
			Witness->Linker = Linker;
			++NumBenignRelinks;
		}
		else if (!Witness->bRelinked)
		{
			Witness->bRelinked = true;
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: %s was relinked to a file that may differ; its resident copy is unverifiable"),
				*Package->GetName());
		}
		if (bCapturing && Witness->bRelinked)
		{
			CapturedRelinked.Add(Package->GetFName());
		}
		return;
	}

	// Ended loading again after Initialize: relinked, and nothing recorded
	// says which file its exports came from.
	if (FLoadWitness* SnapshotRecord = FindLive(Snapshot, Package))
	{
		SnapshotRecord->bRelinked = true;
		if (bCapturing)
		{
			CapturedRelinked.Add(Package->GetFName());
		}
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

FIdentityFacts FExternalChangeState::MakeFacts(UPackage* Package, const FString& FilePath, const TOptional<FAuditFileStat>& CurrentStat,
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
		Facts.bCurrentLinkerMatchesFile = LinkerReadsFile(Linker, FilePath);
	}
	return Facts;
}

void FExternalChangeState::BeginCapture()
{
	ensureMsgf(!bCapturing, TEXT("Fathom: nested end-load capture"));
	bCapturing = true;
	Captured.Reset();
	CapturedRelinked.Reset();
}

FLoadCapture FExternalChangeState::EndCapture()
{
	bCapturing = false;
	FLoadCapture Result;
	Result.Packages = Captured.Array();
	Result.RelinkedResidents = MoveTemp(CapturedRelinked);
	Captured.Reset();
	CapturedRelinked.Reset();
	return Result;
}

bool FExternalChangeState::QualifiesForLoaderReset(const UPackage* Package) const
{
	// Only a clean post-init witness with a known stat: its next import relinks it
	// benignly. A snapshot record, a relinked one, or one with no stat would turn
	// unverifiable on that relink, and every later entry depending on it would
	// defer or retry.
	const FWitnessLookup Lookup = FindRecord(Package);
	if (Lookup.Record == nullptr || !Lookup.bPostInit || Lookup.Record->bRelinked || !HasKnownStat(Lookup.Record->Stat))
	{
		return false;
	}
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

TArray<FName> FExternalChangeState::ClearDeferralsBlockedBy(const TSet<FName>& Blocking)
{
	TArray<FName> Cleared;
	if (Blocking.IsEmpty())
	{
		return Cleared;
	}
	for (auto It = Deferrals.CreateIterator(); It; ++It)
	{
		const FName BlockingPackage = It->Value.BlockingPackage.IsNone() ? It->Key : It->Value.BlockingPackage;
		if (Blocking.Contains(BlockingPackage))
		{
			Cleared.Add(It->Key);
			It.RemoveCurrent();
		}
	}
	return Cleared;
}

const FDeferral* FExternalChangeState::FindDeferral(FName Package) const
{
	return Deferrals.Find(Package);
}
