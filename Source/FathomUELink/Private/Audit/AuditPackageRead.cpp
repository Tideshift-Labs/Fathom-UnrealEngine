#include "Audit/AuditPackageRead.h"

#include "FathomUELinkModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Audit/AuditFileUtils.h"
#include "HAL/FileManager.h"
#include "Misc/EngineVersionComparison.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Serialization/Archive.h"
#include "UObject/PackageFileSummary.h"

namespace
{
	/** FPackageFileSummary warns below this size before reading anything. */
	constexpr int64 MinimumSummaryFileSize = 32;

	/**
	 * A dependency of a renamed package that names a file that exists. Its
	 * entries were saved under the old paths, so one that moved along with it
	 * (a folder move) names nothing any more; the registry's hard dependencies
	 * cover those once it has scanned the new side.
	 */
	bool IsResolvableDependency(FName Dependency)
	{
		const FString Name = Dependency.ToString();
		if (FPackageName::IsScriptPackage(Name))
		{
			return true;
		}
		FString Path;
		if (!FPackageName::TryConvertLongPackageNameToFilename(Name, Path, FPackageName::GetAssetPackageExtension()))
		{
			return false;
		}
		IFileManager& FileManager = IFileManager::Get();
		return FileManager.FileExists(*Path)
			|| FileManager.FileExists(*FPaths::ChangeExtension(Path, FPackageName::GetMapPackageExtension()));
	}

	/** Missing when nothing is at the path, otherwise a failed read worth retrying. */
	EAuditPackageReadStatus MissingOrFailed(const FString& FilePath)
	{
		return IFileManager::Get().FileExists(*FilePath) ? EAuditPackageReadStatus::ReadFailed : EAuditPackageReadStatus::Missing;
	}

	/** Step 3 of ReadPackage: the summary, then the registry data, on the reader that hashed the file. */
	EAuditPackageReadStatus ReadPackageData(FArchive& Reader, const FString& FilePath,
		const FAuditPackageReadOptions& Options, FDiskPackageInfo& Disk)
	{
		FName PackageName = Options.PackageName;
		if (PackageName.IsNone())
		{
			FString Derived;
			if (!FPackageName::TryConvertFilenameToLongPackageName(FilePath, Derived))
			{
				return EAuditPackageReadStatus::InvalidPath;
			}
			PackageName = FName(*Derived);
		}

		Disk.bHasPackageData = true;
		Disk.Summary = AuditPackageRead::ReadSummary(Reader);
		if (!Disk.Summary.bValid)
		{
			return EAuditPackageReadStatus::InvalidSummary;
		}

		// The engine's own package reader, as the gatherer runs it on its threads.
		// It leaks one heap FAssetData per asset read (UE::AssetRegistry::Utils::
		// ReadAssetFile resets its pointer list before the delete loop, 5.5-5.8).
		// The alternative, FPackageReader, is in AssetRegistry/Internal, which a
		// project build cannot include. So callers keep these reads rare.
		Reader.Seek(0);
		IAssetRegistry::FLoadPackageRegistryData Data(/*bInGetDependencies*/ true);
		Options.AssetRegistry->LoadPackageRegistryData(Reader, Data);
		if (Data.Data.IsEmpty())
		{
			return EAuditPackageReadStatus::NoAssets;
		}

		const FName SavedName = Data.Data[0].PackageName;
		Disk.bRenamed = AuditPackageRead::RelocateAssets(Data.Data, PackageName);
		Disk.Assets = MoveTemp(Data.Data);
		Disk.Dependencies = MoveTemp(Data.DataDependencies);
		if (Disk.bRenamed)
		{
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: %s was saved as %s, reading it as renamed"),
				*PackageName.ToString(), *SavedName.ToString());
			Disk.Dependencies.RemoveAll([](FName Dependency) { return !IsResolvableDependency(Dependency); });
		}
		return EAuditPackageReadStatus::Ok;
	}
}

FAuditPackageSummary AuditPackageRead::ReadSummary(FArchive& Reader)
{
	FAuditPackageSummary Result;

	const int64 Size = Reader.TotalSize();
	if (Size < MinimumSummaryFileSize)
	{
		return Result;
	}

	// Every binary save ends with the tag: after the exports, or as the last
	// field of the package trailer's footer. A partial copy does not. Checked
	// first so a cut-off file never drives the summary's allocations.
	uint32 TailTag = 0;
	Reader.Seek(Size - sizeof(TailTag));
	Reader.Serialize(&TailTag, sizeof(TailTag));
	if (Reader.IsError() || TailTag != PACKAGE_FILE_TAG)
	{
		return Result;
	}

	Reader.Seek(0);
	FPackageFileSummary Summary;
	Reader << Summary;

	// On 5.6+ the summary resets the versions to zero when they are too new, so
	// the too-old test catches it there; 5.5 keeps them for IsFileVersionTooNew.
	if (Reader.IsError()
		|| Summary.Tag != PACKAGE_FILE_TAG
		|| !Summary.IsFileVersionValid()
		|| Summary.IsFileVersionTooOld()
		|| Summary.IsFileVersionTooNew()
		|| Summary.GetFileVersionLicenseeUE() > GPackageFileLicenseeUEVersion
		|| Summary.TotalHeaderSize <= 0
		|| Summary.TotalHeaderSize > Size
		|| Summary.PayloadTocOffset > Size)
	{
		return Result;
	}

	Result.FileVersionUE = Summary.GetFileVersionUE();
	Result.SavedHash = Summary.GetSavedHash();
	Result.SavedHashKind = EAuditSavedHashKind::LegacyGuid;
#if !UE_VERSION_OLDER_THAN(5, 6, 0)
	if (Result.FileVersionUE >= EUnrealEngineObjectUE5Version::PACKAGE_SAVED_HASH)
	{
		Result.SavedHashKind = EAuditSavedHashKind::ContentHash;
	}
#endif
	Result.bValid = true;
	return Result;
}

FAuditPackageSummary AuditPackageRead::ReadSummaryFromFile(const FString& Path)
{
	if (TUniquePtr<FArchive> Reader = FAuditFileUtils::OpenSharedReader(Path))
	{
		return ReadSummary(*Reader);
	}
	return FAuditPackageSummary();
}

FAuditPackageReadResult AuditPackageRead::ReadPackage(const FString& FilePath, const FAuditPackageReadOptions& Options)
{
	FAuditPackageReadResult Result;

	const TOptional<FAuditFileStat> Before = FAuditFileStat::Read(FilePath);
	if (!Before.IsSet())
	{
		Result.Status = MissingOrFailed(FilePath);
		return Result;
	}
	Result.Disk.Stat = *Before;

	TUniquePtr<FArchive> Reader = FAuditFileUtils::OpenSharedReader(FilePath);
	if (!Reader)
	{
		Result.Status = MissingOrFailed(FilePath);
		return Result;
	}
	const int64 ReaderSize = Reader->TotalSize();

	if (!Options.bSkipHash)
	{
		Result.Hash = FAuditFileUtils::ComputeArchiveHash(*Reader);
		if (Result.Hash.IsEmpty())
		{
			Result.Status = EAuditPackageReadStatus::ReadFailed;
			return Result;
		}
	}

	if (Options.Cancel != nullptr && Options.Cancel->load(std::memory_order_relaxed))
	{
		Result.Status = EAuditPackageReadStatus::Cancelled;
		return Result;
	}

	Result.Status = EAuditPackageReadStatus::Ok;
	const bool bHashDiffers = Options.ExpectedHash.IsSet() && *Options.ExpectedHash != Result.Hash;
	if (Options.AssetRegistry != nullptr && (Options.bForce || Options.bSkipHash || bHashDiffers))
	{
		Result.Status = ReadPackageData(*Reader, FilePath, Options, Result.Disk);
	}

#if WITH_DEV_AUTOMATION_TESTS
	if (Options.TestHookBeforeFinalStat)
	{
		Options.TestHookBeforeFinalStat();
	}
#endif

	// Release the file before the second stat, so a waiting writer goes ahead.
	Reader.Reset();

	// The open handle saw one size for the whole read; a stat on either side
	// that disagrees means the hash and the data may mix two versions.
	const TOptional<FAuditFileStat> After = FAuditFileStat::Read(FilePath);
	if (!After.IsSet() || *After != *Before || ReaderSize != Before->Size)
	{
		Result.Status = EAuditPackageReadStatus::Changed;
	}
	return Result;
}

bool AuditPackageRead::RelocateAssets(TArray<FAssetData>& Assets, FName PackageName)
{
	const FString NewName = PackageName.ToString();
	const FName NewPath(*FPackageName::GetLongPackagePath(NewName));

	bool bRenamed = false;
	for (FAssetData& Asset : Assets)
	{
		// FName equality ignores case, as Windows paths do.
		if (Asset.PackageName == PackageName)
		{
			continue;
		}
		bRenamed = true;

#if WITH_EDITORONLY_DATA
		// A non-top-level asset's outer path starts with its package name.
		const FName OuterPath = Asset.GetOptionalOuterPathName();
		if (!OuterPath.IsNone())
		{
			const FString OldName = Asset.PackageName.ToString();
			const FString Outer = OuterPath.ToString();
			if (Outer.StartsWith(OldName) && (Outer.Len() == OldName.Len() || Outer[OldName.Len()] == TEXT('.')))
			{
				Asset.SetOptionalOuterPathName(FName(*(NewName + Outer.Mid(OldName.Len()))));
			}
		}
#endif

		Asset.PackageName = PackageName;
		Asset.PackagePath = NewPath;

#if WITH_EDITORONLY_DATA
		// Deprecated since 5.1 but still filled by the engine on 5.5-5.8.
PRAGMA_DISABLE_DEPRECATION_WARNINGS
		Asset.ObjectPath = FName(*Asset.GetObjectPathString());
PRAGMA_ENABLE_DEPRECATION_WARNINGS
#endif
	}
	return bRenamed;
}
