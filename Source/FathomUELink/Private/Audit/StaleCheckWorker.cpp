#include "Audit/StaleCheckWorker.h"

#include "Audit/AuditFileUtils.h"
#include "Audit/AuditPackageRead.h"
#include "Audit/ExternalChangeQueue.h"
#include "FathomUELinkModule.h"
#include "HAL/FileManager.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"

namespace
{
	/** The package's file with Extension, or empty if it has no mounted root. Logs nothing. */
	FString PackageFileWithExtension(const FString& PackageName, const FString& Extension)
	{
		FString FilePath;
		if (!FPackageName::TryConvertLongPackageNameToFilename(PackageName, FilePath, Extension))
		{
			return FString();
		}
		return FPaths::ConvertRelativePathToFull(FilePath);
	}
}

FStaleHashResult StaleCheckWorker::ComputeStaleEntries(FStaleHashJob Job, TSharedRef<std::atomic<bool>> bCancel,
	const IAssetRegistry* AssetRegistry)
{
	FStaleHashResult Result;
	TArray<FStaleCheckEntry>& StaleResults = Result.StaleEntries;

	const auto IsCancelled = [&bCancel, &Result]()
	{
		if (bCancel->load(std::memory_order_relaxed))
		{
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Stale check hashing cancelled"));
			Result.bCancelled = true;
			return true;
		}
		return false;
	};

	for (FStaleCheckEntry& Entry : Job.Entries)
	{
		if (IsCancelled())
		{
			return Result;
		}

		if (Entry.SourcePath.IsEmpty())
		{
			continue;
		}

		// Stat and hash. A stale or forced entry also gets the package data:
		// the re-audit gate needs its summary and dependencies, and they
		// decide how to load it. A fresh entry is never read further, which
		// keeps the engine's leak in that read (see AuditPackageRead.h) to
		// changed files. An empty stored hash (no audit) always differs.
		const FString StoredHash = FAuditFileUtils::ReadStoredAuditHashFromFile(Entry.AuditPath);
		FAuditPackageReadOptions ReadOptions;
		ReadOptions.AssetRegistry = AssetRegistry;
		ReadOptions.PackageName = FName(*Entry.PackageName);
		ReadOptions.ExpectedHash = StoredHash;
		ReadOptions.bForce = Entry.bForce;
		ReadOptions.Cancel = &bCancel.Get();
		FAuditPackageReadResult Read = AuditPackageRead::ReadPackage(Entry.SourcePath, ReadOptions);
		if (Read.Status == EAuditPackageReadStatus::Missing)
		{
			Result.MissingPackages.Add(ReadOptions.PackageName);
			continue;
		}
		if (Read.Hash.IsEmpty())
		{
			UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to compute hash for %s"), *Entry.SourcePath);
			Result.FailedReads.Add(ReadOptions.PackageName);
			continue;
		}

		if (Read.Hash != StoredHash || Entry.bForce)
		{
			Entry.CurrentHash = Read.Hash;
			// A file that changed while it was read, or whose package data did
			// not read, carries no disk data: the gate retries it.
			if (Read.Status == EAuditPackageReadStatus::Ok)
			{
				Entry.Stat = Read.Disk.Stat;
				if (Read.Disk.bHasPackageData)
				{
					Entry.Disk = MakeShared<const FDiskPackageInfo>(MoveTemp(Read.Disk));
				}
			}
			StaleResults.Add(MoveTemp(Entry));
		}
	}

	// Load guard only: there is no audit to compare with, so every one is read.
	// Only changed packages get here, which keeps the read's leak to them.
	for (const FStaleCheckEntry& Guard : Job.GuardOnly)
	{
		if (IsCancelled())
		{
			return Result;
		}
		FAuditPackageReadOptions ReadOptions;
		ReadOptions.AssetRegistry = AssetRegistry;
		ReadOptions.PackageName = FName(*Guard.PackageName);
		ReadOptions.bForce = true;
		ReadOptions.Cancel = &bCancel.Get();
		FAuditPackageReadResult Read = AuditPackageRead::ReadPackage(Guard.SourcePath, ReadOptions);
		if (Read.Status == EAuditPackageReadStatus::Ok && Read.Disk.bHasPackageData)
		{
			Result.GuardAssets.Append(MoveTemp(Read.Disk.Assets));
		}
		else if (Read.NeedsRetry())
		{
			Result.FailedReads.Add(ReadOptions.PackageName);
		}
	}

	return Result;
}

FStaleCheckEntry StaleCheckWorker::MakePackageEntry(FName Package)
{
	FStaleCheckEntry Entry;
	Entry.PackageName = Package.ToString();
	Entry.SourcePath = PackageFileWithExtension(Entry.PackageName, FPackageName::GetAssetPackageExtension());
	Entry.AuditPath = FAuditFileUtils::GetAuditOutputPath(Entry.PackageName);
	return Entry;
}

bool StaleCheckWorker::SourceExists(const FString& PackageName)
{
	IFileManager& FileManager = IFileManager::Get();
	for (const FString& Extension : { FPackageName::GetAssetPackageExtension(), FPackageName::GetMapPackageExtension() })
	{
		const FString Path = PackageFileWithExtension(PackageName, Extension);
		if (!Path.IsEmpty() && FileManager.FileExists(*Path))
		{
			return true;
		}
	}
	return false;
}

FIncrementalPlan StaleCheckWorker::PlanIncrementalBatch(const FExternalChangeBatch& Batch, TFunctionRef<bool(const FString&)> IsAuditable)
{
	FIncrementalPlan Plan;
	IFileManager& FileManager = IFileManager::Get();

	TSet<FName> Seen;
	const auto PlanOne = [&](FName Package)
	{
		bool bAlreadySeen = false;
		Seen.Add(Package, &bAlreadySeen);
		if (bAlreadySeen || Package.IsNone())
		{
			return;
		}
		const FString PackageName = Package.ToString();
		const FString AssetPath = PackageFileWithExtension(PackageName, FPackageName::GetAssetPackageExtension());
		const FString MapPath = PackageFileWithExtension(PackageName, FPackageName::GetMapPackageExtension());
		const bool bAsset = !AssetPath.IsEmpty() && FileManager.FileExists(*AssetPath);
		const bool bMap = !bAsset && !MapPath.IsEmpty() && FileManager.FileExists(*MapPath);
		if (!bAsset && !bMap)
		{
			Plan.SourceAbsent.Add(Package);
			return;
		}
		if (IsAuditable(PackageName))
		{
			if (bAsset)
			{
				Plan.Entries.Add(MakePackageEntry(Package));
			}
			else
			{
				Plan.MapOnly.Add(Package);
			}
			return;
		}
		FStaleCheckEntry Guard;
		Guard.PackageName = PackageName;
		Guard.SourcePath = bAsset ? AssetPath : MapPath;
		Plan.GuardOnly.Add(MoveTemp(Guard));
	};

	for (const FName Package : Batch.Changed)
	{
		PlanOne(Package);
	}
	for (const FName Package : Batch.Removed)
	{
		PlanOne(Package);
	}
	return Plan;
}
