#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "AssetRegistry/IAssetRegistry.h"
#include "Audit/AuditFileUtils.h"
#include "Audit/AuditPackageRead.h"
#include "Audit/StaleCheckClassifier.h"
#include "BlueprintAuditSubsystem.h"
#include "Curves/CurveFloat.h"
#include "Engine/Blueprint.h"
#include "Engine/DataAsset.h"
#include "Engine/Texture2D.h"
#include "HAL/FileManager.h"
#include "Misc/EngineVersionComparison.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "UObject/ObjectRedirector.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"

// Reading package files from disk without loading them: the summary checks,
// the stat and hash read with the registry data, rename handling, and the
// verdict on disk asset data. The package is saved for the test under the
// automation temp directory, which is mounted as /Temp/.

namespace
{
	const TCHAR* SavedAssetName = TEXT("FathomReadSource");

	/** A saved package and where it lives. Deleted, and its objects released, on destruction. */
	struct FSavedPackageFixture
	{
		FString Dir;
		FString File;
		FName PackageName;
		bool bSaved = false;

		/** bAsAsset false saves the object without RF_Public, so the package has no assets. */
		explicit FSavedPackageFixture(bool bAsAsset = true)
		{
			Dir = FPaths::ConvertRelativePathToFull(
				FPaths::AutomationTransientDir() / TEXT("FathomPackageRead") / FGuid::NewGuid().ToString());
			File = Dir / FString(SavedAssetName) + FPackageName::GetAssetPackageExtension();

			FString Name;
			if (!FPackageName::TryConvertFilenameToLongPackageName(File, Name))
			{
				return;
			}
			PackageName = FName(*Name);

			UPackage* Package = CreatePackage(*Name);
			UCurveFloat* Curve = NewObject<UCurveFloat>(Package, SavedAssetName, bAsAsset ? RF_Public | RF_Standalone : RF_Standalone);
			Curve->FloatCurve.AddKey(0.0f, 1.0f);

			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Standalone;
			Args.bSlowTask = false;
			Args.Error = GWarn;
			bSaved = UPackage::SavePackage(Package, Curve, *File, Args);

			// Nothing keeps the objects alive past the next GC.
			Curve->ClearFlags(RF_Standalone | RF_Public);
			Curve->MarkAsGarbage();
			Package->MarkAsGarbage();
		}

		~FSavedPackageFixture()
		{
			IFileManager::Get().DeleteDirectory(*Dir, false, true);
		}

		/** Copy the saved file to another name in the same directory and return its path. */
		FString CopyAs(const TCHAR* Name) const
		{
			const FString Copy = Dir / FString(Name) + FPackageName::GetAssetPackageExtension();
			IFileManager::Get().Copy(*Copy, *File);
			return Copy;
		}

		/** Write a modified copy of the saved file's bytes. */
		FString WriteVariant(const TCHAR* Name, TFunctionRef<void(TArray<uint8>&)> Modify) const
		{
			TArray<uint8> Bytes;
			FFileHelper::LoadFileToArray(Bytes, *File);
			Modify(Bytes);
			const FString Path = Dir / FString(Name) + FPackageName::GetAssetPackageExtension();
			FFileHelper::SaveArrayToFile(Bytes, *Path);
			return Path;
		}

		/** The long package name a file in this directory maps to. */
		FName PackageNameFor(const FString& Path) const
		{
			FString Name;
			FPackageName::TryConvertFilenameToLongPackageName(Path, Name);
			return FName(*Name);
		}
	};

	const IAssetRegistry* GetRegistry()
	{
		return &IAssetRegistry::GetChecked();
	}

	FAuditPackageReadOptions ForcedRead()
	{
		FAuditPackageReadOptions Options;
		Options.AssetRegistry = GetRegistry();
		Options.bForce = true;
		return Options;
	}

	void WriteUInt32(TArray<uint8>& Bytes, int32 Offset, uint32 Value)
	{
		FMemory::Memcpy(Bytes.GetData() + Offset, &Value, sizeof(Value));
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditPackageSummaryTest, "Fathom.Audit.PackageSummary",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditPackageSummaryTest::RunTest(const FString& Parameters)
{
	const FSavedPackageFixture Fixture;
	if (!TestTrue(TEXT("Saved a package to read"), Fixture.bSaved))
	{
		return false;
	}

	// A complete package.
	const FAuditPackageSummary Valid = AuditPackageRead::ReadSummaryFromFile(Fixture.File);
	TestTrue(TEXT("A saved package is valid"), Valid.bValid);
	TestEqual(TEXT("Saved with the current version"), Valid.FileVersionUE.ToValue(), GPackageFileUEVersion.ToValue());
	TestFalse(TEXT("Has a saved hash"), Valid.SavedHash.IsZero());
#if !UE_VERSION_OLDER_THAN(5, 6, 0)
	TestTrue(TEXT("5.6+ saves a content hash"), Valid.HasContentHash());
#else
	TestTrue(TEXT("5.5 saves only the legacy GUID"), Valid.SavedHashKind == EAuditSavedHashKind::LegacyGuid && !Valid.HasContentHash());
#endif

	// A copy still in progress: the end tag is missing.
	const FString NoTail = Fixture.WriteVariant(TEXT("NoTail"), [](TArray<uint8>& Bytes) { Bytes.SetNum(Bytes.Num() - 1); });
	TestFalse(TEXT("Missing the last byte is invalid"), AuditPackageRead::ReadSummaryFromFile(NoTail).bValid);

	// Cut inside the header: the summary itself reads, but the header does not fit.
	const FString HalfHeader = Fixture.WriteVariant(TEXT("HalfHeader"), [](TArray<uint8>& Bytes)
	{
		const int32 Keep = FMath::Max(64, Bytes.Num() / 8);
		Bytes.SetNum(Keep);
		WriteUInt32(Bytes, Keep - 4, PACKAGE_FILE_TAG);
	});
	TestFalse(TEXT("A truncated header is invalid even with an end tag"), AuditPackageRead::ReadSummaryFromFile(HalfHeader).bValid);

	// Corrupt start tag.
	const FString BadTag = Fixture.WriteVariant(TEXT("BadTag"), [](TArray<uint8>& Bytes) { WriteUInt32(Bytes, 0, 0x12345678u); });
	TestFalse(TEXT("A wrong start tag is invalid"), AuditPackageRead::ReadSummaryFromFile(BadTag).bValid);

	// Garbage between correct tags: no usable version, so not a package.
	const FString Garbage = Fixture.WriteVariant(TEXT("Garbage"), [](TArray<uint8>& Bytes)
	{
		Bytes.Init(0, 4096);
		WriteUInt32(Bytes, 0, PACKAGE_FILE_TAG);
		WriteUInt32(Bytes, Bytes.Num() - 4, PACKAGE_FILE_TAG);
	});
	TestFalse(TEXT("Zeros between tags are invalid"), AuditPackageRead::ReadSummaryFromFile(Garbage).bValid);

	const FString Random = Fixture.WriteVariant(TEXT("Random"), [](TArray<uint8>& Bytes)
	{
		FRandomStream Stream(1234);
		for (uint8& Byte : Bytes)
		{
			Byte = static_cast<uint8>(Stream.RandRange(0, 255));
		}
		WriteUInt32(Bytes, 0, PACKAGE_FILE_TAG);
	});
	TestFalse(TEXT("Random bytes after a valid start tag are invalid"), AuditPackageRead::ReadSummaryFromFile(Random).bValid);

	const FString Tiny = Fixture.WriteVariant(TEXT("Tiny"), [](TArray<uint8>& Bytes) { Bytes.SetNum(8); });
	TestFalse(TEXT("A file too small for a summary is invalid"), AuditPackageRead::ReadSummaryFromFile(Tiny).bValid);

	TestFalse(TEXT("A missing file is invalid"), AuditPackageRead::ReadSummaryFromFile(Fixture.Dir / TEXT("Missing.uasset")).bValid);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditPackageReadTest, "Fathom.Audit.PackageRead",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditPackageReadTest::RunTest(const FString& Parameters)
{
	const FSavedPackageFixture Fixture;
	if (!TestTrue(TEXT("Saved a package to read"), Fixture.bSaved))
	{
		return false;
	}
	const FString FileHash = FAuditFileUtils::ComputeFileHash(Fixture.File);
	const FTopLevelAssetPath CurveClass = UCurveFloat::StaticClass()->GetClassPathName();

	// Forced: the full read.
	{
		const FAuditPackageReadResult Read = AuditPackageRead::ReadPackage(Fixture.File, ForcedRead());
		TestTrue(TEXT("Forced read is Ok"), Read.Status == EAuditPackageReadStatus::Ok);
		TestEqual(TEXT("Hash matches ComputeFileHash"), Read.Hash, FileHash);
		TestEqual(TEXT("Stat has the file size"), Read.Disk.Stat.Size, IFileManager::Get().FileSize(*Fixture.File));
		TestTrue(TEXT("Package data was read"), Read.Disk.bHasPackageData && Read.Disk.Summary.bValid);
		TestFalse(TEXT("Not renamed"), Read.Disk.bRenamed);
		if (TestEqual(TEXT("One asset"), Read.Disk.Assets.Num(), 1))
		{
			const FAssetData& Asset = Read.Disk.Assets[0];
			TestEqual(TEXT("Package name"), Asset.PackageName.ToString(), Fixture.PackageName.ToString());
			TestEqual(TEXT("Asset name"), Asset.AssetName.ToString(), FString(SavedAssetName));
			TestEqual(TEXT("Asset class"), Asset.AssetClassPath.ToString(), CurveClass.ToString());
		}
		TestTrue(TEXT("Depends on its class's module"), Read.Disk.Dependencies.Contains(FName(TEXT("/Script/Engine"))));
	}

	// Skip the hash: the package data without the MD5.
	{
		FAuditPackageReadOptions Options;
		Options.AssetRegistry = GetRegistry();
		Options.bSkipHash = true;
		const FAuditPackageReadResult Read = AuditPackageRead::ReadPackage(Fixture.File, Options);
		TestTrue(TEXT("A read without the hash is Ok"), Read.Status == EAuditPackageReadStatus::Ok);
		TestTrue(TEXT("No hash is computed"), Read.Hash.IsEmpty());
		TestTrue(TEXT("The package data is read, as if forced"), Read.Disk.bHasPackageData && Read.Disk.Assets.Num() == 1);
		TestEqual(TEXT("The stat is recorded"), Read.Disk.Stat.Size, IFileManager::Get().FileSize(*Fixture.File));
	}

	// Matching hash, not forced: hash and stat only.
	{
		FAuditPackageReadOptions Options;
		Options.AssetRegistry = GetRegistry();
		Options.ExpectedHash = FileHash;
		const FAuditPackageReadResult Read = AuditPackageRead::ReadPackage(Fixture.File, Options);
		TestTrue(TEXT("Matching read is Ok"), Read.Status == EAuditPackageReadStatus::Ok);
		TestFalse(TEXT("A matching hash skips the package data"), Read.Disk.bHasPackageData);
		TestTrue(TEXT("Stat is still recorded"), Read.Disk.Stat.Size > 0);

		Options.ExpectedHash = FString(TEXT("0123"));
		TestTrue(TEXT("A different hash reads the package data"),
			AuditPackageRead::ReadPackage(Fixture.File, Options).Disk.bHasPackageData);

		Options.ExpectedHash.Reset();
		TestFalse(TEXT("No expected hash, no force: hash only"),
			AuditPackageRead::ReadPackage(Fixture.File, Options).Disk.bHasPackageData);

		FAuditPackageReadOptions NoRegistry = ForcedRead();
		NoRegistry.AssetRegistry = nullptr;
		TestFalse(TEXT("No registry: hash only"), AuditPackageRead::ReadPackage(Fixture.File, NoRegistry).Disk.bHasPackageData);
	}

	// Renamed outside the editor: same bytes, new path.
	{
		const FString Copy = Fixture.CopyAs(TEXT("RenamedCopy"));
		const FName CopyName = Fixture.PackageNameFor(Copy);
		const FAuditPackageReadResult Read = AuditPackageRead::ReadPackage(Copy, ForcedRead());
		TestTrue(TEXT("Renamed read is Ok"), Read.Status == EAuditPackageReadStatus::Ok);
		TestTrue(TEXT("Renamed is detected"), Read.Disk.bRenamed);
		if (TestEqual(TEXT("Renamed copy has one asset"), Read.Disk.Assets.Num(), 1))
		{
			const FAssetData& Asset = Read.Disk.Assets[0];
			TestEqual(TEXT("Relocated package name"), Asset.PackageName.ToString(), CopyName.ToString());
			TestEqual(TEXT("Relocated package path"), Asset.PackagePath.ToString(), FPackageName::GetLongPackagePath(CopyName.ToString()));
			TestEqual(TEXT("Asset name kept"), Asset.AssetName.ToString(), FString(SavedAssetName));
			TestEqual(TEXT("Class kept"), Asset.AssetClassPath.ToString(), CurveClass.ToString());
			TestEqual(TEXT("Object path under the new name"), Asset.GetObjectPathString(),
				CopyName.ToString() + TEXT(".") + SavedAssetName);
		}
		TestTrue(TEXT("Script dependencies survive the rename"), Read.Disk.Dependencies.Contains(FName(TEXT("/Script/Engine"))));

		FAuditPackageReadOptions SavedName = ForcedRead();
		SavedName.PackageName = Fixture.PackageName;
		TestFalse(TEXT("Read under its saved name, it is not renamed"), AuditPackageRead::ReadPackage(Copy, SavedName).Disk.bRenamed);
	}

	// A file that changes while it is read.
	{
		const FString Moving = Fixture.CopyAs(TEXT("Moving"));
		FAuditPackageReadOptions Options = ForcedRead();
		Options.TestHookBeforeFinalStat = [&Moving]()
		{
			IFileManager::Get().SetTimeStamp(*Moving, FDateTime::UtcNow() + FTimespan::FromDays(1));
		};
		const FAuditPackageReadResult Read = AuditPackageRead::ReadPackage(Moving, Options);
		TestTrue(TEXT("A stat change is Changed"), Read.Status == EAuditPackageReadStatus::Changed);
		TestTrue(TEXT("Changed is retried"), Read.NeedsRetry());
		TestEqual(TEXT("Changed still reports the hash it read"), Read.Hash, FileHash);
	}

	// Truncated, and missing.
	{
		const FString Truncated = Fixture.WriteVariant(TEXT("Truncated"), [](TArray<uint8>& Bytes) { Bytes.SetNum(Bytes.Num() - 1); });
		const FAuditPackageReadResult Read = AuditPackageRead::ReadPackage(Truncated, ForcedRead());
		TestTrue(TEXT("A truncated file is InvalidSummary"), Read.Status == EAuditPackageReadStatus::InvalidSummary);
		TestTrue(TEXT("InvalidSummary is retried"), Read.NeedsRetry());
		TestTrue(TEXT("No assets from an invalid summary"), Read.Disk.Assets.IsEmpty());

		const FAuditPackageReadResult Missing = AuditPackageRead::ReadPackage(Fixture.Dir / TEXT("Missing.uasset"), ForcedRead());
		TestTrue(TEXT("A missing file is Missing"), Missing.Status == EAuditPackageReadStatus::Missing);
		TestFalse(TEXT("Missing is not retried"), Missing.NeedsRetry());
		TestTrue(TEXT("Missing has no hash"), Missing.Hash.IsEmpty());
	}

	// Cancelled after hashing: no package data read.
	{
		const std::atomic<bool> bCancelled{true};
		FAuditPackageReadOptions Options = ForcedRead();
		Options.Cancel = &bCancelled;
		const FAuditPackageReadResult Read = AuditPackageRead::ReadPackage(Fixture.File, Options);
		TestTrue(TEXT("A cancelled read is Cancelled"), Read.Status == EAuditPackageReadStatus::Cancelled);
		TestFalse(TEXT("A cancelled read skips the package data"), Read.Disk.bHasPackageData);
		TestFalse(TEXT("Cancelled is not retried"), Read.NeedsRetry());
	}

	// Under no mounted root: no package name to read it as.
	{
		const FString Outside = FPaths::ConvertRelativePathToFull(
			FPaths::ProjectIntermediateDir() / TEXT("FathomPackageRead") / FGuid::NewGuid().ToString() / TEXT("Outside.uasset"));
		ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*FPaths::GetPath(Outside), false, true); };
		IFileManager::Get().Copy(*Outside, *Fixture.File);
		FString Unused;
		if (FPackageName::TryConvertFilenameToLongPackageName(Outside, Unused))
		{
			AddInfo(TEXT("Intermediate is mounted here; skipping the InvalidPath check"));
		}
		else
		{
			TestTrue(TEXT("An unmounted path is InvalidPath"),
				AuditPackageRead::ReadPackage(Outside, ForcedRead()).Status == EAuditPackageReadStatus::InvalidPath);
		}
	}

	// A valid package with no assets.
	{
		const FSavedPackageFixture NoAssets(/*bAsAsset*/ false);
		if (TestTrue(TEXT("Saved a package without assets"), NoAssets.bSaved))
		{
			const FAuditPackageReadResult Read = AuditPackageRead::ReadPackage(NoAssets.File, ForcedRead());
			TestTrue(TEXT("A package without assets is NoAssets"), Read.Status == EAuditPackageReadStatus::NoAssets);
			TestTrue(TEXT("Its summary is still valid"), Read.Disk.Summary.bValid);
			TestTrue(TEXT("NoAssets is retried"), Read.NeedsRetry());
		}
	}

	// A non-top-level asset's outer path moves with its package.
	{
		const FName OldName(TEXT("/Game/FathomTest/Old/MapPkg"));
		const FName NewName(TEXT("/Game/FathomTest/New/MapPkg"));
		FAssetData Inner(OldName, FName(TEXT("/Game/FathomTest/Old")), FName(TEXT("InnerAsset")), CurveClass);
		Inner.SetOptionalOuterPathName(FName(TEXT("/Game/FathomTest/Old/MapPkg.MapPkg:PersistentLevel")));
		TArray<FAssetData> Assets = { Inner };
		TestTrue(TEXT("Relocating reports the rename"), AuditPackageRead::RelocateAssets(Assets, NewName));
		TestEqual(TEXT("Outer path relocated"), Assets[0].GetOptionalOuterPathName().ToString(),
			FString(TEXT("/Game/FathomTest/New/MapPkg.MapPkg:PersistentLevel")));
		TestEqual(TEXT("Inner object path relocated"), Assets[0].GetObjectPathString(),
			FString(TEXT("/Game/FathomTest/New/MapPkg.MapPkg:PersistentLevel.InnerAsset")));
PRAGMA_DISABLE_DEPRECATION_WARNINGS
		TestEqual(TEXT("Deprecated ObjectPath relocated"), Assets[0].ObjectPath.ToString(), Assets[0].GetObjectPathString());
PRAGMA_ENABLE_DEPRECATION_WARNINGS
		TestFalse(TEXT("Not a top-level asset"), Assets[0].IsTopLevelAsset());
		TestFalse(TEXT("Relocating again changes nothing"), AuditPackageRead::RelocateAssets(Assets, NewName));
	}

	// The read's assets go straight into the disk verdict: a curve has no auditor.
	{
		TSet<FTopLevelAssetPath> BlueprintClasses;
		TSet<FTopLevelAssetPath> DataAssetClasses;
		FStaleCheckClassifier::GetClassSets(IAssetRegistry::GetChecked(), BlueprintClasses, DataAssetClasses);
		const FAuditPackageReadResult Read = AuditPackageRead::ReadPackage(Fixture.File, ForcedRead());
		FStaleCheckEntry Entry;
		TestTrue(TEXT("A curve read from disk is NotAudited"),
			FStaleCheckClassifier::ClassifyDiskPackage(Read.Disk.Assets, true, BlueprintClasses, DataAssetClasses, Entry)
				== EDiskPackageVerdict::NotAudited);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditDiskVerdictTest, "Fathom.Audit.DiskVerdict",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditDiskVerdictTest::RunTest(const FString& Parameters)
{
	TSet<FTopLevelAssetPath> BlueprintClasses = { UBlueprint::StaticClass()->GetClassPathName() };
	TSet<FTopLevelAssetPath> DataAssetClasses = { UDataAsset::StaticClass()->GetClassPathName() };

	const FTopLevelAssetPath DataAssetClass = UDataAsset::StaticClass()->GetClassPathName();
	const FTopLevelAssetPath RedirectorClass = UObjectRedirector::StaticClass()->GetClassPathName();
	const FTopLevelAssetPath TextureClass = UTexture2D::StaticClass()->GetClassPathName();
	const FTopLevelAssetPath UnknownClass(FName(TEXT("/Game/FathomTest/BP_NotYetKnown")), FName(TEXT("BP_NotYetKnown_C")));

	const TCHAR* Package = TEXT("/Game/FathomTest/DiskPkg");
	auto Make = [Package](const TCHAR* AssetName, const FTopLevelAssetPath& ClassPath)
	{
		return FAssetData(FName(Package), FName(TEXT("/Game/FathomTest")), FName(AssetName), ClassPath);
	};
	const FAssetData Main = Make(TEXT("DiskPkg"), DataAssetClass);
	const FAssetData Other = Make(TEXT("OtherData"), DataAssetClass);

	auto Verdict = [&](TArray<FAssetData> Assets, bool bSourceExists, FStaleCheckEntry* OutEntry = nullptr)
	{
		FStaleCheckEntry Entry;
		const EDiskPackageVerdict Result = FStaleCheckClassifier::ClassifyDiskPackage(Assets, bSourceExists,
			BlueprintClasses, DataAssetClasses, Entry);
		if (OutEntry)
		{
			*OutEntry = MoveTemp(Entry);
		}
		return Result;
	};

	TestTrue(TEXT("Source absent deletes"), Verdict({ Main }, false) == EDiskPackageVerdict::Delete);
	TestTrue(TEXT("No assets retries"), Verdict({}, true) == EDiskPackageVerdict::Retry);
	TestTrue(TEXT("A redirector deletes"), Verdict({ Make(TEXT("DiskPkg"), RedirectorClass) }, true) == EDiskPackageVerdict::Delete);
	TestTrue(TEXT("A secondary redirector does not delete"),
		Verdict({ Make(TEXT("OldName"), RedirectorClass), Main }, true) == EDiskPackageVerdict::Load);

	FStaleCheckEntry Entry;
	TestTrue(TEXT("A DataAsset loads"), Verdict({ Other, Main }, true, &Entry) == EDiskPackageVerdict::Load);
	TestEqual(TEXT("The main asset is picked, as dedupe picks it"), Entry.Asset.AssetName.ToString(), Main.AssetName.ToString());
	TestEqual(TEXT("The entry is a DataAsset"), static_cast<int32>(Entry.AssetType), static_cast<int32>(EAuditAssetType::DataAsset));

	TestTrue(TEXT("An unknown class retries"), Verdict({ Make(TEXT("DiskPkg"), UnknownClass) }, true) == EDiskPackageVerdict::Retry);
	TestTrue(TEXT("An unknown primary asset retries even beside a known one"),
		Verdict({ Other, Make(TEXT("DiskPkg"), UnknownClass) }, true) == EDiskPackageVerdict::Retry);
	TestTrue(TEXT("An entry wins over an unknown secondary asset"),
		Verdict({ Make(TEXT("OtherUnknown"), UnknownClass), Main }, true, &Entry) == EDiskPackageVerdict::Load);
	TestEqual(TEXT("The known asset is loaded"), Entry.Asset.AssetName.ToString(), Main.AssetName.ToString());
	TestTrue(TEXT("Only unknown secondary assets retry"),
		Verdict({ Make(TEXT("OtherUnknown"), UnknownClass), Make(TEXT("DiskPkg"), TextureClass) }, true) == EDiskPackageVerdict::Retry);

	TestTrue(TEXT("A class no auditor takes is NotAudited, not Delete"),
		Verdict({ Make(TEXT("DiskPkg"), TextureClass) }, true) == EDiskPackageVerdict::NotAudited);
	TestTrue(TEXT("A filtered root is NotAudited, not Delete"),
		Verdict({ FAssetData(FName(TEXT("/Engine/FathomTest/DiskPkg")), FName(TEXT("/Engine/FathomTest")), FName(TEXT("DiskPkg")), DataAssetClass) }, true)
			== EDiskPackageVerdict::NotAudited);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
