#pragma once

#include "CoreMinimal.h"
#include "Audit/AuditFileStat.h"
#include "IO/IoHash.h"
#include "UObject/WeakObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"

class FLinkerLoad;
class UClass;
class UObject;
class UPackage;
struct FAuditPackageSummary;

/**
 * What Fathom knows about the file a resident package's exports came from.
 * Recorded when the package ends loading, refreshed when it is saved to its
 * loaded path, and never refreshed by a relink that differs.
 */
struct FLoadWitness
{
	TWeakObjectPtr<UPackage> Package;

	/** The file's stat when the record was made. Size is -1 if it could not be statted. */
	FAuditFileStat Stat;

	/** UPackage::GetSavedHash when the record was made. */
	FIoHash SavedHash;

	/** The package's linker when the record was made. Identity only, never dereferenced. */
	const FLinkerLoad* Linker = nullptr;

	/** A later end-load re-stamped the package from a file that may differ. Unverifiable until saved. */
	bool bRelinked = false;
};

/** Why a re-audit was deferred instead of loading resident content. */
enum class EReauditDeferReason : uint8
{
	/** The disk file provably differs from the resident copy. */
	Changed,

	/** Nothing proves the resident copy matches the disk file. */
	Unverifiable,

	/** A resident dependency has unsaved changes; saving it overwrites the disk revision. */
	DependencyDirty
};

const TCHAR* LexToString(EReauditDeferReason Reason);

struct FDeferral
{
	EReauditDeferReason Reason = EReauditDeferReason::Unverifiable;

	/** The package whose identity failed: the entry itself, or a dependency. */
	FName BlockingPackage;
};

/** A record found for a resident package. */
struct FWitnessLookup
{
	const FLoadWitness* Record = nullptr;

	/** Record is a witness made after Initialize, not a pre-init snapshot entry. */
	bool bPostInit = false;
};

/**
 * Everything the identity clauses look at for one resident package. Plain
 * data, so the clauses can be tested with synthetic values.
 */
struct FIdentityFacts
{
	/** Null when the package has no record: nothing to compare against. */
	const FLoadWitness* Record = nullptr;
	bool bPostInitWitness = false;

	/** UPackage::GetSavedHash now. */
	FIoHash InMemorySavedHash;

	/** The file's stat now. Unset if it could not be statted. */
	TOptional<FAuditFileStat> CurrentStat;

	/** The file's summary, when it has been read. */
	const FAuditPackageSummary* DiskSummary = nullptr;

	/** FLinkerLoad::FindExistingLinkerForPackage now, and whether it still has its loader. */
	const FLinkerLoad* CurrentLinker = nullptr;
	bool bCurrentLinkerHasLoader = false;

	/** AuditIdentity::OpenLoaderLocksFile, evaluated by the caller. */
	bool bOpenLoaderLocksFile = false;
};

/** The identity clauses of the re-audit gate. See "Identity of a resident package" in the plan. */
namespace AuditIdentity
{
	enum class EVerdict : uint8
	{
		/** Some clause proves the resident copy came from the current file. */
		Verified,

		/** The disk summary's saved hash differs from the recorded one. */
		Changed,

		/** No clause holds and the disk does not prove a difference. */
		Unverifiable,

		/** No clause holds without the disk summary; read it and evaluate again. */
		NeedsSummary
	};

	/** (a): the disk summary has a content hash (5.6+, non-legacy), and it equals the non-zero recorded one. */
	bool ClauseA(const FIdentityFacts& Facts);

	/**
	 * (b) for an entry: a post-init witness whose stat equals the current stat
	 * and whose saved hash equals both the in-memory and the disk values.
	 */
	bool ClauseBEntry(const FIdentityFacts& Facts);

	/** (b) for a dependency, stat only: a post-init witness whose stat equals the current stat and whose saved hash equals the in-memory one. */
	bool ClauseBDependency(const FIdentityFacts& Facts);

	/**
	 * (c), the open loader: on a platform where an attached loader blocks
	 * external writes, the current linker is the recorded one and still has its
	 * loader, and the recorded saved hash equals the in-memory one (which every
	 * linker creation re-stamps, so a reused pointer or a linker created without
	 * an end-load fails it).
	 */
	bool ClauseC(const FIdentityFacts& Facts);

	/**
	 * Accept if the record exists, is not relinked, and any clause holds.
	 * Otherwise Changed if the disk summary proves a difference, else
	 * Unverifiable; NeedsSummary when the answer depends on an unread summary.
	 * Dirty packages are the caller's business.
	 */
	EVerdict Evaluate(const FIdentityFacts& Facts, bool bDependency);

	/**
	 * Clause (c)'s environment: Windows, file.allowdeleteopenfiles absent or
	 * off (5.7+ registers it; checked at runtime because it can be toggled),
	 * and EditorDomain not serving packages (its loader reads another file).
	 */
	bool OpenLoaderLocksFile();

	/** The file a package was loaded from or would load from. Empty if it has none. */
	FString GetPackageFilePath(const UPackage* Package);
}

/**
 * The re-audit's knowledge of resident packages: load witnesses, the pre-init
 * snapshot, deferrals and retry counts. Game thread only.
 */
class FExternalChangeState
{
public:
	/**
	 * WitnessClasses: the classes whose packages are witnessed. With
	 * bIncludeExtensionClasses, each registered extension's WitnessClasses
	 * count too, read on every test so a late-loading extension is covered.
	 */
	explicit FExternalChangeState(TArray<const UClass*> InWitnessClasses, bool bInIncludeExtensionClasses = true);

	/**
	 * The core witness class set: the audited classes, plus the classes whose
	 * assets audits read across packages (parents, row structs, enums,
	 * material functions, blackboards). Extensions add theirs separately.
	 */
	static TArray<const UClass*> GetCoreWitnessClasses();

	bool IsWitnessClass(const UClass* Class) const;

	/** The package's primary asset (FindAssetInPackage) if its class is in the witness class set, else null. */
	UObject* FindWitnessAsset(const UPackage* Package) const;

	/** Record every resident package in the witness class set as the pre-init snapshot. Call once, from Initialize. */
	void TakeSnapshot();

	/** OnEndLoadPackage: record or update a witness for each package in the witness class set. */
	void HandleEndLoad(TConstArrayView<UPackage*> Packages);

	/** A save that updated the package's loaded path: refresh its witness. FileName is the saved file. */
	void HandleLoadedPathSave(UPackage* Package, const FString& FileName);

	//~ The rules, with the facts passed in so tests can drive them.

	/** A pre-init resident package. */
	void RecordSnapshot(UPackage* Package, const TOptional<FAuditFileStat>& Stat, const FIoHash& SavedHash, const FLinkerLoad* Linker);

	/**
	 * An end-load. For a package with a witness: the same saved hash and stat
	 * is a benign relink and only updates the linker; anything else sets
	 * bRelinked. For a snapshot package with no witness: sets the snapshot's
	 * bRelinked. Otherwise: a fresh witness.
	 */
	void RecordEndLoad(UPackage* Package, const TOptional<FAuditFileStat>& Stat, const FIoHash& SavedHash, const FLinkerLoad* Linker);

	/** A loaded-path save: create or refresh the witness and clear bRelinked, snapshot packages included. */
	void RecordLoadedPathSave(UPackage* Package, const TOptional<FAuditFileStat>& Stat, const FIoHash& SavedHash, const FLinkerLoad* Linker);

	/** Mark the package's current record relinked: its content can no longer be trusted to match any file. */
	void MarkRelinked(const UPackage* Package);

	/** The witness for this exact UPackage, else its snapshot entry, else nothing. */
	FWitnessLookup FindRecord(const UPackage* Package) const;

	/** The facts the identity clauses need for a resident package, from its record and its current state. */
	FIdentityFacts MakeFacts(UPackage* Package, const TOptional<FAuditFileStat>& CurrentStat,
		const FAuditPackageSummary* DiskSummary, bool bOpenLoaderLocksFile) const;

	//~ End-load capture around Fathom's own loads, for the re-validation and PR3b's loader reset.

	void BeginCapture();

	/** Stop capturing and return the witnessed packages that ended loading since BeginCapture, once each. */
	TArray<TWeakObjectPtr<UPackage>> EndCapture();

	/**
	 * PR3b's allowlist: the package has a linker, is fully loaded, and its
	 * primary asset is in the witness class set, whose types carry no large
	 * bulk payloads for ResetLoaders to pull in.
	 */
	bool QualifiesForLoaderReset(const UPackage* Package) const;

	//~ Deferrals and retries, by package.

	void RecordDeferral(FName Package, const FDeferral& Deferral);
	void ClearDeferral(FName Package);
	const FDeferral* FindDeferral(FName Package) const;
	const TMap<FName, FDeferral>& GetDeferrals() const { return Deferrals; }

	/** Count one more retry for the package and return the count. */
	int32 NoteRetry(FName Package);
	void ClearRetries(FName Package);
	int32 GetRetryCount(FName Package) const;

	int32 NumWitnesses() const { return Witnesses.Num(); }
	int32 NumSnapshotRecords() const { return Snapshot.Num(); }

private:
	TArray<const UClass*> WitnessClasses;
	bool bIncludeExtensionClasses = true;

	/** Post-init witnesses. Keyed by name; a record whose UPackage is gone is ignored and replaced. */
	TMap<FName, FLoadWitness> Witnesses;

	/** Pre-init residents, from TakeSnapshot. */
	TMap<FName, FLoadWitness> Snapshot;

	TMap<FName, FDeferral> Deferrals;
	TMap<FName, int32> RetryCounts;

	bool bCapturing = false;
	TArray<TWeakObjectPtr<UPackage>> Captured;
};
