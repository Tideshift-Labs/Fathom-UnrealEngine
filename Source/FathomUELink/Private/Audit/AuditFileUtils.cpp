#include "Audit/AuditFileUtils.h"

#include "Audit/AuditLoadGuard.h"
#include "Audit/AuditWrite.h"
#include "FathomUELinkModule.h"
#include "Engine/Blueprint.h"
#include "EdGraph/EdGraphPin.h"
#include "HAL/CriticalSection.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Misc/SecureHash.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "HAL/FileManagerGeneric.h"

#include <atomic>
#include "UObject/TopLevelAssetPath.h"

namespace
{
	const FString GamePackageRoot = TEXT("/Game/");
	const FString PluginsAuditPrefix = TEXT("_Plugins/");

	FString ExtractMountName(const FString& PackageName)
	{
		// Package paths are /MountName/... ; pull out MountName.
		if (!PackageName.StartsWith(TEXT("/")))
		{
			return FString();
		}
		const int32 NextSlash = PackageName.Find(TEXT("/"), ESearchCase::CaseSensitive, ESearchDir::FromStart, 1);
		if (NextSlash <= 1)
		{
			return PackageName.Mid(1);
		}
		return PackageName.Mid(1, NextSlash - 1);
	}

	bool IsProjectPluginMountName(const FString& MountName)
	{
		// Cache results per mount name. Plugin enable/disable mid-session is rare;
		// the editor restart that follows will rebuild the cache.
		static FCriticalSection CacheLock;
		static TMap<FString, bool> Cache;

		{
			FScopeLock Lock(&CacheLock);
			if (const bool* Cached = Cache.Find(MountName))
			{
				return *Cached;
			}
		}

		bool bIsProjectPlugin = false;
		if (TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(MountName))
		{
			bIsProjectPlugin = Plugin->GetType() == EPluginType::Project;
		}

		FScopeLock Lock(&CacheLock);
		Cache.Add(MountName, bIsProjectPlugin);
		return bIsProjectPlugin;
	}

	FString EscapeManifestJson(const FString& In)
	{
		FString Out;
		Out.Reserve(In.Len() + 8);
		for (const TCHAR Ch : In)
		{
			switch (Ch)
			{
			case TEXT('"'):  Out += TEXT("\\\""); break;
			case TEXT('\\'): Out += TEXT("\\\\"); break;
			case TEXT('\n'): Out += TEXT("\\n"); break;
			case TEXT('\r'): Out += TEXT("\\r"); break;
			case TEXT('\t'): Out += TEXT("\\t"); break;
			default:         Out.AppendChar(Ch); break;
			}
		}
		return Out;
	}
}

FString FAuditFileUtils::GetVariableTypeString(const FEdGraphPinType& PinType)
{
	FString TypeStr = PinType.PinCategory.ToString();

	if (PinType.PinSubCategoryObject.IsValid())
	{
		TypeStr = PinType.PinSubCategoryObject->GetName();
	}

	switch (PinType.ContainerType)
	{
	case EPinContainerType::Array:
		TypeStr = FString::Printf(TEXT("Array<%s>"), *TypeStr);
		break;
	case EPinContainerType::Set:
		TypeStr = FString::Printf(TEXT("Set<%s>"), *TypeStr);
		break;
	case EPinContainerType::Map:
		{
			FString ValueType = TEXT("?");
			if (PinType.PinValueType.TerminalSubCategoryObject.IsValid())
			{
				ValueType = PinType.PinValueType.TerminalSubCategoryObject->GetName();
			}
			else if (!PinType.PinValueType.TerminalCategory.IsNone())
			{
				ValueType = PinType.PinValueType.TerminalCategory.ToString();
			}
			TypeStr = FString::Printf(TEXT("Map<%s, %s>"), *TypeStr, *ValueType);
		}
		break;
	default:
		break;
	}

	return TypeStr;
}

FString FAuditFileUtils::GetAuditOutputPath(const UBlueprint* BP)
{
	return GetAuditOutputPath(BP->GetOutermost()->GetName());
}

FString FAuditFileUtils::GetAuditBaseDir()
{
	const FString VersionDir = FString::Printf(TEXT("v%d"), AuditSchemaVersion);
	return FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("Saved") / TEXT("Fathom") / TEXT("Audit") / VersionDir);
}

FString FAuditFileUtils::GetAuditOutputPath(const FString& PackageName)
{
	// /Game/Foo/Bar      -> <base>/Foo/Bar.md
	// /MyPlugin/Foo/Bar  -> <base>/_Plugins/MyPlugin/Foo/Bar.md
	if (PackageName.StartsWith(GamePackageRoot))
	{
		FString RelativePath = PackageName;
		RelativePath.RightChopInline(GamePackageRoot.Len());
		return GetAuditBaseDir() / RelativePath + TEXT(".md");
	}

	const FString MountName = ExtractMountName(PackageName);
	if (!MountName.IsEmpty())
	{
		const FString MountPrefix = FString::Printf(TEXT("/%s/"), *MountName);
		FString RelativePath = PackageName;
		if (RelativePath.StartsWith(MountPrefix))
		{
			RelativePath.RightChopInline(MountPrefix.Len());
		}
		return GetAuditBaseDir() / PluginsAuditPrefix + MountName / RelativePath + TEXT(".md");
	}

	// Fallback: drop the leading slash and write under base.
	FString Fallback = PackageName;
	Fallback.RemoveFromStart(TEXT("/"));
	return GetAuditBaseDir() / Fallback + TEXT(".md");
}

bool FAuditFileUtils::IsAuditablePackage(const FString& PackageName)
{
	// Exclude One-File-Per-Actor / external-object packages from any content root.
	// These are level data (placed actors and their components), not first-class
	// assets we want to audit, and they're often missing from disk during edits
	// which produces noisy hash-failure warnings.
	if (PackageName.Contains(FPackagePath::GetExternalActorsFolderName()) ||
		PackageName.Contains(FPackagePath::GetExternalObjectsFolderName()))
	{
		return false;
	}

	if (PackageName.StartsWith(GamePackageRoot))
	{
		return true;
	}

	const FString MountName = ExtractMountName(PackageName);
	if (MountName.IsEmpty() || MountName == TEXT("Game"))
	{
		return false;
	}

	return IsProjectPluginMountName(MountName);
}

FString FAuditFileUtils::PackageNameFromRelativeAuditPath(const FString& RelPath)
{
	if (RelPath.IsEmpty())
	{
		return FString();
	}

	if (RelPath.StartsWith(PluginsAuditPrefix))
	{
		FString Remainder = RelPath;
		Remainder.RightChopInline(PluginsAuditPrefix.Len());
		// Remainder is now <PluginName>/<rest>
		int32 Slash = INDEX_NONE;
		if (!Remainder.FindChar(TEXT('/'), Slash) || Slash <= 0)
		{
			return FString();
		}
		const FString PluginName = Remainder.Left(Slash);
		const FString Rest = Remainder.Mid(Slash + 1);
		return FString::Printf(TEXT("/%s/%s"), *PluginName, *Rest);
	}

	return TEXT("/Game/") + RelPath;
}

bool FAuditFileUtils::DeleteAuditFile(const FString& FilePath)
{
	IFileManager& FM = IFileManager::Get();
	if (!FM.FileExists(*FilePath))
	{
		return true;
	}

	if (FM.Delete(*FilePath))
	{
		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Deleted audit file %s"), *FilePath);
		return true;
	}

	UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to delete audit file %s"), *FilePath);
	return false;
}

FString FAuditFileUtils::ToProjectRelativeSourcePath(const FString& AbsPath)
{
	if (AbsPath.IsEmpty())
	{
		return FString();
	}

	FString Normalized = AbsPath;
	FPaths::NormalizeFilename(Normalized);

	FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	FPaths::NormalizeDirectoryName(ProjectDir);
	if (!ProjectDir.EndsWith(TEXT("/")))
	{
		ProjectDir += TEXT("/");
	}

	if (Normalized.StartsWith(ProjectDir, ESearchCase::IgnoreCase))
	{
		return Normalized.RightChop(ProjectDir.Len());
	}

	return Normalized;
}

FString FAuditFileUtils::GetSourceFilePath(const FString& PackageName)
{
	FString FilePath;
	if (FPackageName::TryConvertLongPackageNameToFilename(PackageName, FilePath, FPackageName::GetAssetPackageExtension()))
	{
		return FPaths::ConvertRelativePathToFull(FilePath);
	}
	UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to resolve source path for %s"), *PackageName);
	return FString();
}

TUniquePtr<FArchive> FAuditFileUtils::OpenSharedReader(const FString& Path)
{
	// The physical platform file, because wrappers do not override the flags
	// overload and the base implementation rejects AllowDelete.
	IPlatformFile& PlatformFile = IPlatformFile::GetPlatformPhysical();

	TUniquePtr<IFileHandle> Handle;
	FFileOpenResult Result = PlatformFile.OpenRead(*Path,
		IPlatformFile::EOpenReadFlags::AllowWrite | IPlatformFile::EOpenReadFlags::AllowDelete);
	if (Result.HasValue())
	{
		Handle = Result.StealValue();
	}
	else if (PlatformFile.FileExists(*Path))
	{
		// Possibly a platform without share-delete, possibly a transient error.
		// A plain read still gets the hash; it just may block a sync meanwhile.
		static std::atomic<bool> bLoggedFallback{false};
		if (!bLoggedFallback.exchange(true))
		{
			UE_LOG(LogFathomUELink, Log, TEXT("Fathom: Shared read of %s failed (%s), falling back to a plain read. Logged once."),
				*Path, *Result.GetError().GetMessage());
		}
		Handle.Reset(PlatformFile.OpenRead(*Path, true));
	}

	if (!Handle)
	{
		return nullptr;
	}

	// Silent: a file read mid-write or truncated is expected here, and callers
	// check IsError and log in their own terms instead of an engine Error.
	const int64 Size = Handle->Size();
	return MakeUnique<FArchiveFileReaderGeneric>(Handle.Release(), *Path, Size, PLATFORM_FILE_READER_BUFFER_SIZE, FILEREAD_Silent);
}

FString FAuditFileUtils::ComputeArchiveHash(FArchive& Reader)
{
	const FMD5Hash Hash = FMD5Hash::HashFileFromArchive(&Reader);
	return Hash.IsValid() && !Reader.IsError() ? LexToString(Hash) : FString();
}

FString FAuditFileUtils::ComputeFileHash(const FString& FilePath)
{
	if (TUniquePtr<FArchive> Reader = OpenSharedReader(FilePath))
	{
		FString Hash = ComputeArchiveHash(*Reader);
		if (!Hash.IsEmpty())
		{
			return Hash;
		}
	}
	UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to compute hash for %s"), *FilePath);
	return FString();
}

FString FAuditFileUtils::ReadStoredAuditHash(const FString& AuditContent)
{
	// Only a "Hash: " at the start of a line, so body text cannot match.
	static const FString HashPrefix = TEXT("Hash: ");
	static const FString LineHashPrefix = TEXT("\n") + HashPrefix;
	int32 Pos = INDEX_NONE;
	if (AuditContent.StartsWith(HashPrefix, ESearchCase::CaseSensitive))
	{
		Pos = HashPrefix.Len();
	}
	else
	{
		Pos = AuditContent.Find(LineHashPrefix, ESearchCase::CaseSensitive);
		if (Pos == INDEX_NONE)
		{
			return FString();
		}
		Pos += LineHashPrefix.Len();
	}
	int32 EndPos = AuditContent.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Pos);
	if (EndPos == INDEX_NONE)
	{
		EndPos = AuditContent.Len();
	}
	return AuditContent.Mid(Pos, EndPos - Pos).TrimEnd();
}

FString FAuditFileUtils::ReadStoredAuditHashFromFile(const FString& AuditPath)
{
	// Shared, so an on-save replace of this audit is not blocked meanwhile.
	TUniquePtr<FArchive> Reader = OpenSharedReader(AuditPath);
	FString Content;
	if (!Reader || !FFileHelper::LoadFileToString(Content, *Reader))
	{
		return FString();
	}
	return ReadStoredAuditHash(Content);
}

bool FAuditFileUtils::WriteAuditFile(const FString& Content, const FString& OutputPath)
{
	if (AuditWrite::WriteAtomic(Content, OutputPath))
	{
		UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Audit saved to %s"), *OutputPath);
		return true;
	}
	return false;
}

void FAuditFileUtils::WriteAuditManifest()
{
	const FString VersionDir = FString::Printf(TEXT("v%d"), AuditSchemaVersion);
	const FString AuditDir = FString::Printf(TEXT("Saved/Fathom/Audit/%s"), *VersionDir);

	// Assets deliberately left without an audit file. Surfaced here so tooling can
	// tell "this asset is broken" apart from "Fathom missed it".
	FString SkippedJson;
	{
		const TArray<FAuditSkipRecord>& Records = FAuditLoadGuard::GetSkipRecords();
		for (int32 i = 0; i < Records.Num(); ++i)
		{
			SkippedJson += FString::Printf(
				TEXT("%s\n    {\"package\": \"%s\", \"reason\": \"%s\", \"detail\": \"%s\"}"),
				i == 0 ? TEXT("") : TEXT(","),
				*EscapeManifestJson(Records[i].PackageName),
				FAuditLoadGuard::ToString(Records[i].Reason),
				*EscapeManifestJson(Records[i].Detail));
		}
		if (!SkippedJson.IsEmpty())
		{
			SkippedJson += TEXT("\n  ");
		}
	}

	const FString Json = FString::Printf(
		TEXT("{\n  \"version\": %d,\n  \"auditDir\": \"%s\",\n  \"skipped\": [%s]\n}\n"),
		AuditSchemaVersion, *AuditDir, *SkippedJson);

	const FString ManifestPath = FPaths::ConvertRelativePathToFull(
		FPaths::ProjectDir() / TEXT("Saved") / TEXT("Fathom") / TEXT("audit-manifest.json"));

	if (AuditWrite::WriteAtomic(Json, ManifestPath))
	{
		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Wrote audit manifest to %s"), *ManifestPath);
	}
	else
	{
		UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to write audit manifest to %s"), *ManifestPath);
	}
}

bool FAuditFileUtils::IsSupportedBlueprintClass(const FTopLevelAssetPath& ClassPath)
{
	// Previously excluded ControlRig/RigVM because LoadObject triggered fatal
	// assertions. With ControlRig and RigVMDeveloper modules now linked as
	// dependencies, the subsystems are initialized and loading should be safe.
	return true;
}
