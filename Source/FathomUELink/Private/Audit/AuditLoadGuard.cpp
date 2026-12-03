#include "Audit/AuditLoadGuard.h"

#include "Audit/AuditFileUtils.h"
#include "Audit/AuditWrite.h"
#include "FathomUELinkModule.h"

#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Blueprint/BlueprintSupport.h"
#include "Engine/Blueprint.h"
#include "HAL/FileManager.h"
#include "Misc/AssetRegistryInterface.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "UObject/UObjectGlobals.h"

namespace
{
	/** Guards the state below. All calls are expected on the game thread; the lock is cheap insurance. */
	FCriticalSection GuardLock;

	bool bGuardInitialized = false;

	/** Package name -> why it must not be loaded. */
	TMap<FString, FAuditSkipRecord> UnloadablePackages;

	/** Packages that seeded the closure: the assets the user actually needs to repair. */
	TArray<FString> SeedPackages;

	/** Loadable packages whose registry metadata looks wrong. Reported, not skipped. */
	TArray<FAuditSkipRecord> SuspectPackages;

	FString GetFathomSavedDir()
	{
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("Saved") / TEXT("Fathom"));
	}

	FString GetBreadcrumbPath()
	{
		return GetFathomSavedDir() / TEXT("loading.breadcrumb");
	}

	FString GetQuarantinePath()
	{
		return GetFathomSavedDir() / TEXT("quarantine.txt");
	}

	FString GetSkipReportPath()
	{
		return GetFathomSavedDir() / TEXT("skipped.md");
	}

	void ReadQuarantineFile(TArray<FString>& OutPackages)
	{
		TArray<FString> Lines;
		if (!FFileHelper::LoadFileToStringArray(Lines, *GetQuarantinePath()))
		{
			return;
		}

		for (FString& Line : Lines)
		{
			Line.TrimStartAndEndInline();
			if (!Line.IsEmpty() && !Line.StartsWith(TEXT("#")))
			{
				OutPackages.AddUnique(Line);
			}
		}
	}

	void WriteQuarantineFile(const TArray<FString>& Packages)
	{
		FString Content =
			TEXT("# Fathom: packages that crashed the editor while loading.\n")
			TEXT("# They are skipped by the audit. Delete a line to retry that package\n")
			TEXT("# after repairing (or re-saving) the asset.\n");

		for (const FString& Package : Packages)
		{
			Content += Package;
			Content += TEXT("\n");
		}

		FFileHelper::SaveStringToFile(Content, *GetQuarantinePath());
	}

	/**
	 * Promote a breadcrumb that survived the previous session to the quarantine
	 * list. Returns the package names to quarantine (existing plus any new one).
	 */
	void LoadQuarantineAndPromoteBreadcrumb(TArray<FString>& OutQuarantined)
	{
		ReadQuarantineFile(OutQuarantined);

		FString Breadcrumb;
		const FString BreadcrumbPath = GetBreadcrumbPath();
		if (FFileHelper::LoadFileToString(Breadcrumb, *BreadcrumbPath))
		{
			Breadcrumb.TrimStartAndEndInline();
			if (!Breadcrumb.IsEmpty())
			{
				UE_LOG(LogFathomUELink, Error,
					TEXT("Fathom: The previous editor session died while loading %s. ")
					TEXT("That package is now quarantined and will not be audited. ")
					TEXT("Repair or re-save the asset, then remove its line from %s to re-enable it."),
					*Breadcrumb, *GetQuarantinePath());

				OutQuarantined.AddUnique(Breadcrumb);
				WriteQuarantineFile(OutQuarantined);
			}
			IFileManager::Get().Delete(*BreadcrumbPath, false, true, true);
		}
	}

	/** Nesting depth of FScopedAuditBreadcrumb. Only the outermost scope touches the file. */
	int32 BreadcrumbDepth = 0;

	/** Object path for a package, e.g. /Game/AI/BP_Foo -> /Game/AI/BP_Foo.BP_Foo */
	FString MakeObjectPath(const FString& PackageName)
	{
		return PackageName + TEXT(".") + FPackageName::GetShortName(PackageName);
	}

	bool ShouldSkipLoad(const FString& PackageName)
	{
		FScopeLock Lock(&GuardLock);
		if (const FAuditSkipRecord* Record = UnloadablePackages.Find(PackageName))
		{
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Skipping unloadable asset %s (%s)"),
				*PackageName, FAuditLoadGuard::ToString(Record->Reason));
			return true;
		}
		return false;
	}
}

void FAuditLoadGuard::Initialize(IAssetRegistry& AssetRegistry)
{
	FScopeLock Lock(&GuardLock);
	if (bGuardInitialized)
	{
		return;
	}
	bGuardInitialized = true;

	const double StartTime = FPlatformTime::Seconds();

	// --- Layer 2: packages that killed a previous session ---
	TArray<FString> Quarantined;
	LoadQuarantineAndPromoteBreadcrumb(Quarantined);

	for (const FString& Package : Quarantined)
	{
		FAuditSkipRecord Record;
		Record.PackageName = Package;
		Record.Reason = EAuditSkipReason::QuarantinedAfterCrash;
		Record.Detail = TEXT("A previous editor session died while loading this package.");
		UnloadablePackages.Add(Package, MoveTemp(Record));
		SeedPackages.AddUnique(Package);
	}

	// --- Layer 1: Blueprints the registry already tells us are fatal to load ---
	// Scan every Blueprint, not just auditable ones: a broken Blueprint anywhere
	// taints the /Game assets that hard-reference it.
	TArray<FAssetData> AllBlueprints;
	AssetRegistry.GetAssetsByClass(UBlueprint::StaticClass()->GetClassPathName(), AllBlueprints, true);

	for (const FAssetData& Asset : AllBlueprints)
	{
		const FString PackageName = Asset.PackageName.ToString();

		if (!IsLoadSafeBlueprintAsset(Asset))
		{
			UE_LOG(LogFathomUELink, Error,
				TEXT("Fathom: Blueprint %s has no generated class and is fatal to load (UBlueprint::PostLoad asserts). ")
				TEXT("It and everything that hard-references it will be skipped. Re-save or delete the asset to fix this."),
				*PackageName);

			FAuditSkipRecord Record;
			Record.PackageName = PackageName;
			Record.Reason = EAuditSkipReason::BrokenGeneratedClass;
			Record.Detail = TEXT("GeneratedClass tag is None. Loading this asset asserts inside UBlueprint::PostLoad.");
			UnloadablePackages.Add(PackageName, MoveTemp(Record));
			SeedPackages.AddUnique(PackageName);
			continue;
		}

		// Not fatal, but a Blueprint with no parent class is broken in a way that
		// makes its audit output meaningless. Worth telling the user about.
		FString ParentClass;
		if (Asset.GetTagValue(FBlueprintTags::ParentClassPath, ParentClass))
		{
			ParentClass.TrimStartAndEndInline();
			if (ParentClass.IsEmpty() || ParentClass == TEXT("None"))
			{
				FAuditSkipRecord Record;
				Record.PackageName = PackageName;
				Record.Reason = EAuditSkipReason::Suspect;
				Record.Detail = TEXT("ParentClass tag is None. The asset still loads, but its audit is likely incomplete.");
				SuspectPackages.Add(MoveTemp(Record));
			}
		}
	}

	// --- Taint the transitive hard-referencer closure ---
	// A hard package dependency is loaded together with its referencer, so
	// auditing an unrelated asset that hard-references a broken Blueprint dies in
	// exactly the same place. Soft references are deliberately not followed: they
	// resolve lazily and never crash a load.
	const int32 SeedCount = SeedPackages.Num();
	if (SeedCount > 0)
	{
		// Worklist of (package to expand, seed that tainted it). Grown in place;
		// the index cursor avoids repeatedly reallocating a queue.
		TArray<TPair<FString, FString>> Pending;
		Pending.Reserve(SeedCount);
		for (const FString& Seed : SeedPackages)
		{
			Pending.Emplace(Seed, Seed);
		}

		const UE::AssetRegistry::FDependencyQuery HardOnly(UE::AssetRegistry::EDependencyQuery::Hard);

		for (int32 Cursor = 0; Cursor < Pending.Num(); ++Cursor)
		{
			const FString CurrentPackage = Pending[Cursor].Key;
			const FString CurrentSeed = Pending[Cursor].Value;

			TArray<FName> Referencers;
			AssetRegistry.GetReferencers(FName(*CurrentPackage), Referencers,
				UE::AssetRegistry::EDependencyCategory::Package, HardOnly);

			for (const FName& Referencer : Referencers)
			{
				const FString ReferencerPackage = Referencer.ToString();
				if (UnloadablePackages.Contains(ReferencerPackage))
				{
					continue;
				}

				FAuditSkipRecord Record;
				Record.PackageName = ReferencerPackage;
				Record.Reason = EAuditSkipReason::TaintedByHardReference;
				Record.Detail = FString::Printf(
					TEXT("Reaches %s through hard references, so loading this also loads that."), *CurrentSeed);
				UnloadablePackages.Add(ReferencerPackage, MoveTemp(Record));

				Pending.Emplace(ReferencerPackage, CurrentSeed);
			}
		}
	}

	const double Elapsed = FPlatformTime::Seconds() - StartTime;

	if (UnloadablePackages.Num() > 0)
	{
		const int32 TaintedCount = UnloadablePackages.Num() - SeedCount;
		UE_LOG(LogFathomUELink, Warning,
			TEXT("Fathom: %d unloadable seed asset(s); %d further package(s) tainted through hard references. ")
			TEXT("%d package(s) total will be skipped. See Saved/Fathom/skipped.md."),
			SeedCount, TaintedCount, UnloadablePackages.Num());

		for (const FString& Seed : SeedPackages)
		{
			UE_LOG(LogFathomUELink, Warning, TEXT("Fathom:   unloadable seed asset: %s"), *Seed);
		}
	}

	if (SuspectPackages.Num() > 0)
	{
		UE_LOG(LogFathomUELink, Warning,
			TEXT("Fathom: %d Blueprint(s) have no parent class. They still load, but their audits are likely incomplete."),
			SuspectPackages.Num());
	}

	UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Load guard initialized in %.2fs (%d Blueprint(s) scanned)"),
		Elapsed, AllBlueprints.Num());
}

bool FAuditLoadGuard::IsLoadSafeBlueprintAsset(const FAssetData& AssetData)
{
	FString GeneratedClass;
	if (!AssetData.GetTagValue(FBlueprintTags::GeneratedClassPath, GeneratedClass))
	{
		// Tag absent. Content saved before the tag existed is still loadable, so
		// do not skip on a missing tag.
		return true;
	}

	GeneratedClass.TrimStartAndEndInline();
	return !GeneratedClass.IsEmpty() && GeneratedClass != TEXT("None");
}

bool FAuditLoadGuard::IsUnloadable(const FString& PackageName)
{
	FScopeLock Lock(&GuardLock);
	return UnloadablePackages.Contains(PackageName);
}

bool FAuditLoadGuard::HasUnloadablePackages()
{
	FScopeLock Lock(&GuardLock);
	return UnloadablePackages.Num() > 0;
}

UObject* FAuditLoadGuard::TryLoadAuditableAsset(const FAssetData& AssetData, bool* bOutSkipped)
{
	const FString PackageName = AssetData.PackageName.ToString();

	if (ShouldSkipLoad(PackageName))
	{
		if (bOutSkipped)
		{
			*bOutSkipped = true;
		}
		return nullptr;
	}

	const FScopedAuditBreadcrumb Breadcrumb(PackageName);
	return AssetData.GetAsset();
}

UObject* FAuditLoadGuard::TryLoadAuditableAsset(const FString& PackageName, bool* bOutSkipped)
{
	if (ShouldSkipLoad(PackageName))
	{
		if (bOutSkipped)
		{
			*bOutSkipped = true;
		}
		return nullptr;
	}

	const FScopedAuditBreadcrumb Breadcrumb(PackageName);
	return LoadObject<UObject>(nullptr, *MakeObjectPath(PackageName));
}

const TArray<FString>& FAuditLoadGuard::GetSeedPackages()
{
	return SeedPackages;
}

const TArray<FAuditSkipRecord>& FAuditLoadGuard::GetSkipRecords()
{
	// Rebuilt on demand so callers get a stable, ordered view: seeds first (the
	// assets to repair), then collateral, then suspects.
	static TArray<FAuditSkipRecord> Records;

	FScopeLock Lock(&GuardLock);

	Records.Reset();

	for (const FString& Seed : SeedPackages)
	{
		if (const FAuditSkipRecord* Record = UnloadablePackages.Find(Seed))
		{
			Records.Add(*Record);
		}
	}

	for (const TPair<FString, FAuditSkipRecord>& Pair : UnloadablePackages)
	{
		if (Pair.Value.Reason != EAuditSkipReason::TaintedByHardReference)
		{
			continue;
		}
		// Only report packages we would otherwise have audited. A tainted asset
		// outside the audit scope is noise.
		if (FAuditFileUtils::IsAuditablePackage(Pair.Key))
		{
			Records.Add(Pair.Value);
		}
	}

	Records.Append(SuspectPackages);

	return Records;
}

void FAuditLoadGuard::WriteSkipReport()
{
	const TArray<FAuditSkipRecord>& Records = GetSkipRecords();
	const FString ReportPath = GetSkipReportPath();

	if (Records.Num() == 0)
	{
		IFileManager::Get().Delete(*ReportPath, false, true, true);
		return;
	}

	FString Content;
	Content += TEXT("# Fathom: assets excluded from the audit\n\n");
	Content += TEXT("These packages have no audit file. This is not a Fathom failure, the assets ")
		TEXT("themselves need attention.\n\n");

	auto AppendSection = [&Content, &Records](const TCHAR* Heading, const TCHAR* Intro, EAuditSkipReason Reason)
	{
		TArray<const FAuditSkipRecord*> Matching;
		for (const FAuditSkipRecord& Record : Records)
		{
			if (Record.Reason == Reason)
			{
				Matching.Add(&Record);
			}
		}

		if (Matching.Num() == 0)
		{
			return;
		}

		Content += FString::Printf(TEXT("## %s (%d)\n\n"), Heading, Matching.Num());
		Content += Intro;
		Content += TEXT("\n\n");

		for (const FAuditSkipRecord* Record : Matching)
		{
			Content += FString::Printf(TEXT("- `%s`\n  - %s\n"), *Record->PackageName, *Record->Detail);
		}
		Content += TEXT("\n");
	};

	AppendSection(
		TEXT("Fatal to load"),
		TEXT("Loading these assets terminates the editor. Re-save them from a working copy, or delete them."),
		EAuditSkipReason::BrokenGeneratedClass);

	AppendSection(
		TEXT("Quarantined after a crash"),
		TEXT("A previous editor session died while loading each of these. Fathom will not touch them again. ")
		TEXT("After repairing an asset, remove its line from `Saved/Fathom/quarantine.txt`."),
		EAuditSkipReason::QuarantinedAfterCrash);

	AppendSection(
		TEXT("Skipped because they hard-reference a broken asset"),
		TEXT("These assets are fine. They are skipped only because loading them also loads a broken one. ")
		TEXT("Fixing the assets above restores all of them."),
		EAuditSkipReason::TaintedByHardReference);

	AppendSection(
		TEXT("Suspect but audited"),
		TEXT("These loaded successfully, but their registry metadata is broken enough that the audit ")
		TEXT("output may be incomplete."),
		EAuditSkipReason::Suspect);

	if (AuditWrite::WriteAtomic(Content, ReportPath))
	{
		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Wrote skip report to %s"), *ReportPath);
	}
	else
	{
		UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to write skip report to %s"), *ReportPath);
	}
}

void FAuditLoadGuard::WriteBreadcrumb(const FString& PackageName)
{
	// SaveStringToFile closes the handle before returning, so the name is durably
	// on disk the instant before the risky work starts, and survives a hard abort.
	FFileHelper::SaveStringToFile(PackageName, *GetBreadcrumbPath());
}

void FAuditLoadGuard::ClearBreadcrumb()
{
	IFileManager::Get().Delete(*GetBreadcrumbPath(), false, true, true);
}

FScopedAuditBreadcrumb::FScopedAuditBreadcrumb(const FString& PackageName)
{
	bOwnsBreadcrumb = (BreadcrumbDepth == 0);
	++BreadcrumbDepth;

	if (bOwnsBreadcrumb)
	{
		FAuditLoadGuard::WriteBreadcrumb(PackageName);
	}
}

FScopedAuditBreadcrumb::~FScopedAuditBreadcrumb()
{
	--BreadcrumbDepth;

	if (bOwnsBreadcrumb)
	{
		FAuditLoadGuard::ClearBreadcrumb();
	}
}

const TCHAR* FAuditLoadGuard::ToString(EAuditSkipReason Reason)
{
	switch (Reason)
	{
	case EAuditSkipReason::BrokenGeneratedClass:   return TEXT("broken_generated_class");
	case EAuditSkipReason::TaintedByHardReference: return TEXT("tainted_by_hard_reference");
	case EAuditSkipReason::QuarantinedAfterCrash:  return TEXT("quarantined_after_crash");
	case EAuditSkipReason::Suspect:                return TEXT("suspect");
	default:                                       return TEXT("unknown");
	}
}
