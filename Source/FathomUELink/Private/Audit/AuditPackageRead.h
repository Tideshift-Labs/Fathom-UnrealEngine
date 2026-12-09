#pragma once

#include "CoreMinimal.h"
#include "AssetRegistry/AssetData.h"
#include "Audit/AuditFileStat.h"
#include "IO/IoHash.h"
#include "UObject/ObjectVersion.h"

#include <atomic>

class FArchive;
class IAssetRegistry;

/** What a package summary's saved hash field holds. */
enum class EAuditSavedHashKind : uint8
{
	/** No summary was read, or it was invalid. */
	None,

	/**
	 * The legacy package GUID, widened to an FIoHash: always on 5.5, and on
	 * 5.6+ for files saved before PACKAGE_SAVED_HASH. It changes on every save
	 * unless SAVE_KeepGUID, and on 5.5 on autosaves too. It is the same value
	 * UPackage::GetSavedHash returns for a package loaded from that file, so an
	 * equality test against a resident package works, but equal GUIDs do not
	 * prove equal content.
	 */
	LegacyGuid,

	/** 5.6+ files at or after PACKAGE_SAVED_HASH: a hash of the header and exports. */
	ContentHash
};

/** The parts of a package file summary the re-audit checks, read from disk. */
struct FAuditPackageSummary
{
	FPackageFileVersion FileVersionUE;

	/** FPackageFileSummary::GetSavedHash. What it means depends on SavedHashKind. */
	FIoHash SavedHash;

	EAuditSavedHashKind SavedHashKind = EAuditSavedHashKind::None;

	/**
	 * The file looks like a complete package this engine can read: the tag
	 * matches, the versions are neither too old nor too new nor unversioned,
	 * TotalHeaderSize and PayloadTocOffset fit in the file, and the file ends
	 * with PACKAGE_FILE_TAG. A copy still in progress usually fails the last.
	 */
	bool bValid = false;

	/** SavedHash proves content identity, not just a save identity. */
	bool HasContentHash() const { return bValid && SavedHashKind == EAuditSavedHashKind::ContentHash; }
};

/** A package as it is on disk, read without loading it. */
struct FDiskPackageInfo
{
	/**
	 * The registry's assets for the file, under the package name derived from
	 * the file path, not the one it was saved under. Empty unless
	 * bHasPackageData.
	 */
	TArray<FAssetData> Assets;

	/**
	 * Packages the file imports or references, without dependency flags, so
	 * soft references and editor-only imports are included: a superset of its
	 * hard dependencies. For a renamed package, entries that resolve to no file
	 * are dropped, since they likely name siblings under their old paths.
	 */
	TArray<FName> Dependencies;

	FAuditPackageSummary Summary;

	/** The file's stat before it was read. Matches the stat after when the read status is Ok. */
	FAuditFileStat Stat;

	/** The file was saved under another package name: renamed or moved outside the editor. */
	bool bRenamed = false;

	/**
	 * The package data read ran: Summary is filled, and Assets and Dependencies
	 * too if the summary was valid and the registry read succeeded. Otherwise
	 * only Stat is set.
	 */
	bool bHasPackageData = false;
};

/** How a worker read of a package file ended. */
enum class EAuditPackageReadStatus : uint8
{
	/** Hashed, and if the package data was read, it was valid and had assets. */
	Ok,

	/** No file at the path: the source is absent. */
	Missing,

	/** The file exists but could not be statted, opened or hashed. */
	ReadFailed,

	/** The stat or size changed during the read: the file is being written. */
	Changed,

	/** The package data was read and the summary is invalid (truncated, garbage, too new). */
	InvalidSummary,

	/** Options.Cancel was set after hashing; nothing past the hash was read. */
	Cancelled,

	/**
	 * The registry read returned no assets. It fails on missing, invalid or
	 * newer custom versions and on a licensee mismatch, and a valid package
	 * with no assets also lands here.
	 */
	NoAssets,

	/** The path is under no mounted content root, so it has no package name. */
	InvalidPath
};

struct FAuditPackageReadOptions
{
	/**
	 * Needed for the package data read. Fetch it on the game thread and pass it
	 * in. Null means hash only.
	 */
	const IAssetRegistry* AssetRegistry = nullptr;

	/**
	 * The package name the file should have. When None it is derived from the
	 * file path, which is what the registry does for files it scans.
	 */
	FName PackageName;

	/** When set, a hash that differs from it triggers the package data read. Unset: no comparison. */
	TOptional<FString> ExpectedHash;

	/** Read the package data even when the hash matches. */
	bool bForce = false;

	/**
	 * Do not hash the file: read only the summary and, with a registry, the
	 * package data (bForce is implied). For callers that need what the file
	 * holds but not its hash, such as the reload offer's check on the game
	 * thread. Result.Hash stays empty.
	 */
	bool bSkipHash = false;

	/**
	 * The run's cancel flag, checked after hashing, so a worker abandoned by
	 * Deinitialize never calls into the registry. Must outlive the call.
	 */
	const std::atomic<bool>* Cancel = nullptr;

#if WITH_DEV_AUTOMATION_TESTS
	/** Tests only: runs after the reads, with the file still open, before the second stat. */
	TFunction<void()> TestHookBeforeFinalStat;
#endif
};

struct FAuditPackageReadResult
{
	EAuditPackageReadStatus Status = EAuditPackageReadStatus::ReadFailed;

	/** MD5 of the file, lowercase hex. Set for every status except Missing and ReadFailed, unless Options.bSkipHash. */
	FString Hash;

	/**
	 * Disk.Stat is the stat before the read, set for every status except
	 * Missing and ReadFailed; it is the file's current stat only when Status is
	 * Ok. The rest of Disk is filled only when Disk.bHasPackageData.
	 */
	FDiskPackageInfo Disk;

	/** Worth trying again later: the file may be mid-write or its read failed. */
	bool NeedsRetry() const
	{
		return Status == EAuditPackageReadStatus::ReadFailed || Status == EAuditPackageReadStatus::Changed
			|| Status == EAuditPackageReadStatus::InvalidSummary || Status == EAuditPackageReadStatus::NoAssets;
	}
};

namespace AuditPackageRead
{
	/**
	 * Read and validate a package file summary from Reader's start. Leaves the
	 * reader's position undefined. Any thread.
	 */
	FAuditPackageSummary ReadSummary(FArchive& Reader);

	/**
	 * ReadSummary on the file at Path, through FAuditFileUtils::OpenSharedReader.
	 * Returns no stat: a caller that caches by stat must stat around it. Any thread.
	 */
	FAuditPackageSummary ReadSummaryFromFile(const FString& Path);

	/**
	 * The worker read, on one shared reader:
	 * 1. stat;
	 * 2. MD5;
	 * 3. if the hash differs from Options.ExpectedHash, or bForce, and an
	 *    asset registry is given: the summary, and if it is valid, the
	 *    registry data with dependencies, renamed to the path's package name;
	 * 4. stat again; any change is Status Changed.
	 * Any thread. Nothing here touches UObjects.
	 *
	 * Step 3 leaks: the engine's LoadPackageRegistryData leaks the FAssetData it
	 * reads, on every version (see "Carried into PR5" in
	 * docs/technical/external-change-reaudit-plan.md).
	 * Keep package data reads to changed or forced files, never a whole-project
	 * sweep.
	 */
	FAuditPackageReadResult ReadPackage(const FString& FilePath, const FAuditPackageReadOptions& Options);

	/**
	 * Rebuild registry data read from a file under PackageName, keeping the
	 * asset names, classes, tags and flags. Returns true if any asset was saved
	 * under another package name. The class path is never relocated, and
	 * neither are tag values: GeneratedClass, ParentClass and other path tags
	 * still name the saved package.
	 */
	bool RelocateAssets(TArray<FAssetData>& Assets, FName PackageName);
}
