#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "AssetRegistry/IAssetRegistry.h"
#include "Audit/AuditExtensionRegistry.h"
#include "Audit/AuditPackageRead.h"
#include "Audit/ExternalChangeState.h"
#include "Audit/ReauditGate.h"
#include "BlueprintAuditSubsystem.h"
#include "Curves/CurveFloat.h"
#include "Engine/Blueprint.h"
#include "Engine/DataAsset.h"
#include "Engine/DataTable.h"
#include "Engine/Texture2D.h"
#include "Engine/UserDefinedEnum.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialInterface.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "UObject/Linker.h"
#include "UObject/LinkerLoad.h"
#include "UObject/ObjectRedirector.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"

// The re-audit's load witnesses, identity clauses, and gate. Packages for the
// end-to-end checks are saved under the automation temp directory, which is
// mounted as /Temp/, then loaded back so the loader and the witness see them
// exactly as they would a project asset.

namespace
{
	/** A witness class set of one class no audit uses, so tests never collide with real witnesses. */
	FExternalChangeState MakeTestState()
	{
		return FExternalChangeState({ UCurveFloat::StaticClass() }, /*bIncludeExtensionClasses*/ false);
	}

	FString MakeTestDir(const TCHAR* Name)
	{
		return FPaths::ConvertRelativePathToFull(FPaths::AutomationTransientDir() / Name / FGuid::NewGuid().ToString());
	}

	/** An in-memory package with a curve named after it, so it is the package's primary asset. Never saved. */
	UPackage* MakeMemoryPackage(const FString& Name)
	{
		UPackage* Package = CreatePackage(*Name);
		NewObject<UCurveFloat>(Package, *FPackageName::GetShortName(Name), RF_Public | RF_Standalone);
		return Package;
	}

	void ReleasePackage(UPackage* Package)
	{
		if (Package == nullptr)
		{
			return;
		}
		ForEachObjectWithPackage(Package, [](UObject* Object)
		{
			Object->ClearFlags(RF_Standalone | RF_Public);
			Object->MarkAsGarbage();
			return true;
		});
		Package->MarkAsGarbage();
	}

	/**
	 * Save a package holding one curve named AssetName with one key at Value,
	 * to Dir/AssetName.uasset, and release it from memory. Returns the
	 * package name, or None on failure.
	 */
	FName SaveCurvePackage(const FString& Dir, const TCHAR* AssetName, float Value)
	{
		const FString File = Dir / FString(AssetName) + FPackageName::GetAssetPackageExtension();
		FString Name;
		if (!FPackageName::TryConvertFilenameToLongPackageName(File, Name))
		{
			return NAME_None;
		}
		UPackage* Package = CreatePackage(*Name);
		UCurveFloat* Curve = NewObject<UCurveFloat>(Package, AssetName, RF_Public | RF_Standalone);
		Curve->FloatCurve.AddKey(0.0f, Value);

		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Standalone;
		Args.bSlowTask = false;
		Args.Error = GWarn;
		const bool bSaved = UPackage::SavePackage(Package, Curve, *File, Args);
		ReleasePackage(Package);
		return bSaved ? FName(*Name) : NAME_None;
	}

	/**
	 * Save a package holding a redirector named AssetName to Target, a hard
	 * import, to Dir/AssetName.uasset, and release it. Returns the package
	 * name, or None on failure.
	 */
	FName SaveRedirectorPackage(const FString& Dir, const TCHAR* AssetName, UObject* Target)
	{
		const FString File = Dir / FString(AssetName) + FPackageName::GetAssetPackageExtension();
		FString Name;
		if (!FPackageName::TryConvertFilenameToLongPackageName(File, Name))
		{
			return NAME_None;
		}
		UPackage* Package = CreatePackage(*Name);
		UObjectRedirector* Redirector = NewObject<UObjectRedirector>(Package, AssetName, RF_Public | RF_Standalone);
		Redirector->DestinationObject = Target;

		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Standalone;
		Args.bSlowTask = false;
		Args.Error = GWarn;
		const bool bSaved = UPackage::SavePackage(Package, Redirector, *File, Args);
		ReleasePackage(Package);
		return bSaved ? FName(*Name) : NAME_None;
	}

	FString FileFor(FName Package)
	{
		FString Path;
		FPackageName::TryConvertLongPackageNameToFilename(Package.ToString(), Path, FPackageName::GetAssetPackageExtension());
		return FPaths::ConvertRelativePathToFull(Path);
	}

	/** A stale-check entry as Phase 2 leaves it: forced read, disk data and stat set. */
	bool MakeEntryFromDisk(FName Package, FStaleCheckEntry& OutEntry, TFunctionRef<void(FDiskPackageInfo&)> Modify)
	{
		FAuditPackageReadOptions Options;
		Options.AssetRegistry = &IAssetRegistry::GetChecked();
		Options.PackageName = Package;
		Options.bForce = true;
		FAuditPackageReadResult Read = AuditPackageRead::ReadPackage(FileFor(Package), Options);
		if (Read.Status != EAuditPackageReadStatus::Ok || Read.Disk.Assets.IsEmpty())
		{
			return false;
		}
		OutEntry = FStaleCheckEntry::FromAsset(Read.Disk.Assets[0], EAuditAssetType::DataAsset);
		OutEntry.CurrentHash = Read.Hash;
		OutEntry.Stat = Read.Disk.Stat;
		Modify(Read.Disk);
		OutEntry.Disk = MakeShared<const FDiskPackageInfo>(MoveTemp(Read.Disk));
		return true;
	}

	const FLinkerLoad* FakeLinker(uintptr_t Value)
	{
		// Linkers are compared, never dereferenced.
		return reinterpret_cast<const FLinkerLoad*>(Value);
	}

	FIoHash HashOf(const char* Text)
	{
		return FIoHash::HashBuffer(Text, FCStringAnsi::Strlen(Text));
	}

	FAuditFileStat MakeStat(int64 Size, int64 Ticks)
	{
		FAuditFileStat Stat;
		Stat.Size = Size;
		Stat.ModificationTime = FDateTime(Ticks);
		return Stat;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditWitnessTest, "Fathom.Audit.Witness",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditWitnessTest::RunTest(const FString& Parameters)
{
	// The witness class set.
	{
		const FExternalChangeState Core(FExternalChangeState::GetCoreWitnessClasses(), /*bIncludeExtensionClasses*/ false);
		TestTrue(TEXT("Blueprints are witnessed"), Core.IsWitnessClass(UBlueprint::StaticClass()));
		TestTrue(TEXT("DataAssets are witnessed"), Core.IsWitnessClass(UPrimaryDataAsset::StaticClass()));
		TestTrue(TEXT("DataTables are witnessed"), Core.IsWitnessClass(UDataTable::StaticClass()));
		TestTrue(TEXT("Enums are witnessed"), Core.IsWitnessClass(UUserDefinedEnum::StaticClass()));
		TestTrue(TEXT("Materials are witnessed"), Core.IsWitnessClass(UMaterialInterface::StaticClass()));
		TestTrue(TEXT("Material functions are witnessed"), Core.IsWitnessClass(UMaterialFunctionInterface::StaticClass()));
		TestFalse(TEXT("Textures are not witnessed"), Core.IsWitnessClass(UTexture2D::StaticClass()));
		TestFalse(TEXT("Curves are not witnessed"), Core.IsWitnessClass(UCurveFloat::StaticClass()));

		// Extension classes are read on every test, so a late extension counts.
		const FName ExtensionName(TEXT("FathomWitnessTestExtension"));
		const FExternalChangeState WithExtensions(FExternalChangeState::GetCoreWitnessClasses());
		TestFalse(TEXT("No extension witnesses curves"), WithExtensions.IsWitnessClass(UCurveFloat::StaticClass()));
		FAuditExtensionRegistry::FExtension Extension;
		Extension.Name = ExtensionName;
		Extension.WitnessClasses = { UCurveFloat::StaticClass() };
		FAuditExtensionRegistry::Get().RegisterExtension(MoveTemp(Extension));
		ON_SCOPE_EXIT { FAuditExtensionRegistry::Get().UnregisterExtension(ExtensionName); };
		TestTrue(TEXT("An extension's witness class counts once registered"), WithExtensions.IsWitnessClass(UCurveFloat::StaticClass()));
	}

	const FString Root = FString(TEXT("/Temp/FathomWitness/")) + FGuid::NewGuid().ToString();
	UPackage* const Package = MakeMemoryPackage(Root / TEXT("Witnessed"));
	UPackage* const PreInit = MakeMemoryPackage(Root / TEXT("PreInit"));
	ON_SCOPE_EXIT
	{
		ReleasePackage(Package);
		ReleasePackage(PreInit);
	};

	FExternalChangeState State = MakeTestState();
	TestNotNull(TEXT("The primary asset of a witnessed class is found"), State.FindWitnessAsset(Package));

	const FAuditFileStat StatA = MakeStat(100, 1000);
	const FAuditFileStat StatB = MakeStat(100, 2000);
	const FIoHash HashOne = HashOf("one");
	const FIoHash HashTwo = HashOf("two");

	// First end-load: a fresh witness.
	TestNull(TEXT("No record before any end-load"), State.FindRecord(Package).Record);
	State.RecordEndLoad(Package, StatA, HashOne, FakeLinker(0x1000));
	{
		const FWitnessLookup Lookup = State.FindRecord(Package);
		if (TestNotNull(TEXT("First end-load records a witness"), Lookup.Record))
		{
			TestTrue(TEXT("It is a post-init witness"), Lookup.bPostInit);
			TestTrue(TEXT("It records the stat"), Lookup.Record->Stat == StatA);
			TestTrue(TEXT("It records the saved hash"), Lookup.Record->SavedHash == HashOne);
			TestTrue(TEXT("It records the linker"), Lookup.Record->Linker == FakeLinker(0x1000));
			TestFalse(TEXT("It is not relinked"), Lookup.Record->bRelinked);
		}
	}

	// A relink from the same file is benign: only the linker moves.
	TestEqual(TEXT("No benign relink yet"), State.GetNumBenignRelinks(), 0);
	State.RecordEndLoad(Package, StatA, HashOne, FakeLinker(0x2000));
	TestTrue(TEXT("A benign relink updates the linker"), State.FindRecord(Package).Record->Linker == FakeLinker(0x2000));
	TestFalse(TEXT("A benign relink is not relinked"), State.FindRecord(Package).Record->bRelinked);
	TestEqual(TEXT("A benign relink is counted"), State.GetNumBenignRelinks(), 1);

	// A relink from a file that differs is not, and the record keeps the old values.
	State.RecordEndLoad(Package, StatB, HashOne, FakeLinker(0x3000));
	TestTrue(TEXT("A relink with another stat is relinked"), State.FindRecord(Package).Record->bRelinked);
	TestTrue(TEXT("A relink that differs does not refresh the record"), State.FindRecord(Package).Record->Stat == StatA);
	TestTrue(TEXT("Nor the linker"), State.FindRecord(Package).Record->Linker == FakeLinker(0x2000));
	State.RecordEndLoad(Package, StatA, HashOne, FakeLinker(0x2500));
	TestTrue(TEXT("A later matching relink leaves it relinked"), State.FindRecord(Package).Record->bRelinked);
	TestEqual(TEXT("And is not counted as benign"), State.GetNumBenignRelinks(), 1);

	// A loaded-path save makes the file match memory again.
	State.RecordLoadedPathSave(Package, StatB, HashTwo, nullptr);
	TestFalse(TEXT("A save clears relinked"), State.FindRecord(Package).Record->bRelinked);
	TestTrue(TEXT("A save refreshes the hash"), State.FindRecord(Package).Record->SavedHash == HashTwo);
	State.RecordEndLoad(Package, StatB, HashOne, FakeLinker(0x4000));
	TestTrue(TEXT("A relink with another hash is relinked"), State.FindRecord(Package).Record->bRelinked);

	// An unknown stat never proves a relink benign.
	State.RecordLoadedPathSave(Package, TOptional<FAuditFileStat>(), HashTwo, FakeLinker(0x5000));
	State.RecordEndLoad(Package, TOptional<FAuditFileStat>(), HashTwo, FakeLinker(0x5000));
	TestTrue(TEXT("A relink with no stat is relinked"), State.FindRecord(Package).Record->bRelinked);

	// The pre-init snapshot: an end-load marks it relinked and creates no witness.
	State.RecordSnapshot(PreInit, HashOne, FakeLinker(0x6000));
	{
		const FWitnessLookup Lookup = State.FindRecord(PreInit);
		TestTrue(TEXT("A snapshot record is found"), Lookup.Record != nullptr && !Lookup.bPostInit);
	}
	const int32 WitnessesBefore = State.NumWitnesses();
	State.RecordEndLoad(PreInit, StatA, HashOne, FakeLinker(0x6000));
	{
		const FWitnessLookup Lookup = State.FindRecord(PreInit);
		TestTrue(TEXT("An end-load of a snapshot package marks it relinked, even with the same values"),
			Lookup.Record != nullptr && !Lookup.bPostInit && Lookup.Record->bRelinked);
		TestEqual(TEXT("An end-load of a snapshot package creates no witness"), State.NumWitnesses(), WitnessesBefore);
	}
	State.RecordLoadedPathSave(PreInit, StatB, HashTwo, nullptr);
	{
		const FWitnessLookup Lookup = State.FindRecord(PreInit);
		TestTrue(TEXT("A save of a snapshot package creates a clean witness"),
			Lookup.Record != nullptr && Lookup.bPostInit && !Lookup.Record->bRelinked);
	}

	// Capture around a load: each witnessed package once, nothing outside it,
	// and the residents it relinked.
	UPackage* const Fresh = MakeMemoryPackage(Root / TEXT("Fresh"));
	ON_SCOPE_EXIT { ReleasePackage(Fresh); };
	State.RecordLoadedPathSave(Package, StatB, HashTwo, nullptr);
	State.BeginCapture();
	State.RecordEndLoad(Package, StatA, HashTwo, nullptr);
	State.RecordEndLoad(Package, StatA, HashTwo, nullptr);
	State.RecordEndLoad(PreInit, StatB, HashTwo, nullptr);
	State.RecordEndLoad(Fresh, StatA, HashOne, nullptr);
	const FLoadCapture Captured = State.EndCapture();
	TestEqual(TEXT("Capture lists each package once"), Captured.Packages.Num(), 3);
	TestTrue(TEXT("A resident the capture relinked is reported"), Captured.RelinkedResidents.Contains(Package->GetFName()));
	TestFalse(TEXT("A benign relink is not"), Captured.RelinkedResidents.Contains(PreInit->GetFName()));
	TestFalse(TEXT("Nor a first load"), Captured.RelinkedResidents.Contains(Fresh->GetFName()));
	State.RecordEndLoad(Package, StatB, HashTwo, nullptr);
	State.BeginCapture();
	{
		const FLoadCapture Empty = State.EndCapture();
		TestTrue(TEXT("Nothing is captured from before BeginCapture"), Empty.Packages.IsEmpty() && Empty.RelinkedResidents.IsEmpty());
	}

	// The snapshot skips packages that never ended loading.
	{
		FExternalChangeState Snapshotted = MakeTestState();
		Snapshotted.TakeSnapshot();
		TestNull(TEXT("A package created in memory is not in the snapshot"), Snapshotted.FindRecord(Package).Record);
	}

	// Late extension classes: their resident packages join the snapshot.
	{
		// Marked end-loaded by hand: a real load would need a GC first, which
		// would trip over other tests' garbage.
		UPackage* const Late = MakeMemoryPackage(Root / TEXT("LateCurve"));
		Late->SetHasBeenEndLoaded(true);
		// Resident before the registration, ending loading again (a relink) in
		// the first batch after it, before any other snapshot chance.
		UPackage* const LateBatch = MakeMemoryPackage(Root / TEXT("LateBatchCurve"));
		LateBatch->SetHasBeenEndLoaded(true);
		ON_SCOPE_EXIT
		{
			ReleasePackage(Late);
			ReleasePackage(LateBatch);
		};
		{
			FExternalChangeState ExtensionsOnly({}, /*bIncludeExtensionClasses*/ true);
			ExtensionsOnly.TakeSnapshot();
			TestNull(TEXT("Curves are not witnessed before the extension registers"), ExtensionsOnly.FindRecord(Late).Record);

			int32 Broadcasts = 0;
			const FDelegateHandle RegisteredHandle = FAuditExtensionRegistry::Get().OnExtensionRegistered().AddLambda([&Broadcasts]() { ++Broadcasts; });
			const FName LateExtension(TEXT("FathomLateWitnessTestExtension"));
			FAuditExtensionRegistry::FExtension Extension;
			Extension.Name = LateExtension;
			Extension.WitnessClasses = { UCurveFloat::StaticClass() };
			FAuditExtensionRegistry::Get().RegisterExtension(MoveTemp(Extension));
			FAuditExtensionRegistry::Get().OnExtensionRegistered().Remove(RegisteredHandle);
			ON_SCOPE_EXIT { FAuditExtensionRegistry::Get().UnregisterExtension(LateExtension); };
			TestEqual(TEXT("Registration is broadcast"), Broadcasts, 1);

			UPackage* const Batch[] = { LateBatch };
			ExtensionsOnly.HandleEndLoad(Batch);
			const FWitnessLookup Lookup = ExtensionsOnly.FindRecord(Late);
			TestTrue(TEXT("A resident package of a late class is snapshotted"), Lookup.Record != nullptr && !Lookup.bPostInit && !Lookup.Record->bRelinked);
			const FWitnessLookup BatchLookup = ExtensionsOnly.FindRecord(LateBatch);
			TestTrue(TEXT("One ending loading in that batch is a relinked snapshot record, not a fresh witness"),
				BatchLookup.Record != nullptr && !BatchLookup.bPostInit && BatchLookup.Record->bRelinked);
			const int32 Records = ExtensionsOnly.NumSnapshotRecords();
			ExtensionsOnly.SnapshotLateExtensionClasses();
			TestEqual(TEXT("Nothing new registered, nothing new recorded"), ExtensionsOnly.NumSnapshotRecords(), Records);
		}
	}

	// A record belongs to its UPackage: once that is gone, the name is free.
	{
		UPackage* const Doomed = MakeMemoryPackage(Root / TEXT("Doomed"));
		State.RecordEndLoad(Doomed, StatA, HashOne, nullptr);
		TestNotNull(TEXT("The doomed package has a witness"), State.FindRecord(Doomed).Record);
		ReleasePackage(Doomed);
		TestNull(TEXT("A garbage package's record is not found"), State.FindRecord(Doomed).Record);
	}

	// Deferrals and retries.
	const FName Entry(TEXT("/Game/FathomTest/Entry"));
	const FName Blocking(TEXT("/Game/FathomTest/Parent"));
	State.RecordDeferral(Entry, FDeferral{ EReauditDeferReason::Changed, Blocking });
	if (const FDeferral* Deferral = State.FindDeferral(Entry); TestNotNull(TEXT("A deferral is recorded"), Deferral))
	{
		TestTrue(TEXT("With its reason"), Deferral->Reason == EReauditDeferReason::Changed);
		TestEqual(TEXT("And its blocking package"), Deferral->BlockingPackage, Blocking);
	}
	State.RecordDeferral(Entry, FDeferral{ EReauditDeferReason::DependencyDirty, Entry });
	TestTrue(TEXT("A later deferral replaces the earlier one"),
		State.FindDeferral(Entry) != nullptr && State.FindDeferral(Entry)->Reason == EReauditDeferReason::DependencyDirty);
	TestEqual(TEXT("One deferral per package"), State.GetDeferrals().Num(), 1);
	State.ClearDeferral(Entry);
	TestNull(TEXT("A cleared deferral is gone"), State.FindDeferral(Entry));
	TestEqual(TEXT("Reason names match the log format"), FString(LexToString(EReauditDeferReason::DependencyDirty)), FString(TEXT("dependency-dirty")));

	TestEqual(TEXT("First retry"), State.NoteRetry(Entry), 1);
	TestEqual(TEXT("Second retry"), State.NoteRetry(Entry), 2);
	State.ClearRetries(Entry);
	TestEqual(TEXT("Retries clear"), State.GetRetryCount(Entry), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditIdentityTest, "Fathom.Audit.Identity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditIdentityTest::RunTest(const FString& Parameters)
{
	using AuditIdentity::EVerdict;

	const FAuditFileStat StatA = MakeStat(100, 1000);
	const FAuditFileStat StatB = MakeStat(100, 2000);
	const FIoHash HashOne = HashOf("one");
	const FIoHash HashTwo = HashOf("two");

	FLoadWitness Record;
	Record.Stat = StatA;
	Record.SavedHash = HashOne;
	Record.Linker = FakeLinker(0x1000);

	FAuditPackageSummary ContentSame;
	ContentSame.bValid = true;
	ContentSame.SavedHash = HashOne;
	ContentSame.SavedHashKind = EAuditSavedHashKind::ContentHash;
	FAuditPackageSummary ContentOther = ContentSame;
	ContentOther.SavedHash = HashTwo;
	FAuditPackageSummary LegacySame = ContentSame;
	LegacySame.SavedHashKind = EAuditSavedHashKind::LegacyGuid;
	FAuditPackageSummary LegacyOther = LegacySame;
	LegacyOther.SavedHash = HashTwo;
	FAuditPackageSummary Invalid = ContentSame;
	Invalid.bValid = false;

	// A post-init witness of an unchanged file, its loader released.
	FIdentityFacts Base;
	Base.Record = &Record;
	Base.bPostInitWitness = true;
	Base.InMemorySavedHash = HashOne;
	Base.CurrentStat = StatA;

	// (a)
	{
		FIdentityFacts Facts = Base;
		Facts.DiskSummary = &ContentSame;
		TestTrue(TEXT("(a) holds for an equal content hash"), AuditIdentity::ClauseA(Facts));
		Facts.bPostInitWitness = false;
		Facts.CurrentStat.Reset();
		TestTrue(TEXT("(a) needs neither a post-init witness nor a stat"), AuditIdentity::ClauseA(Facts));
		Facts.DiskSummary = &LegacySame;
		TestFalse(TEXT("(a) never accepts a legacy GUID"), AuditIdentity::ClauseA(Facts));
		Facts.DiskSummary = &ContentOther;
		TestFalse(TEXT("(a) fails for another content hash"), AuditIdentity::ClauseA(Facts));
		Facts.DiskSummary = &Invalid;
		TestFalse(TEXT("(a) fails for an invalid summary"), AuditIdentity::ClauseA(Facts));
		Facts.DiskSummary = nullptr;
		TestFalse(TEXT("(a) fails without a summary"), AuditIdentity::ClauseA(Facts));

		FLoadWitness Zero = Record;
		Zero.SavedHash = FIoHash();
		FAuditPackageSummary ZeroSummary = ContentSame;
		ZeroSummary.SavedHash = FIoHash();
		Facts.Record = &Zero;
		Facts.DiskSummary = &ZeroSummary;
		TestFalse(TEXT("(a) never accepts a zero hash"), AuditIdentity::ClauseA(Facts));
	}

	// (b) for an entry.
	{
		FIdentityFacts Facts = Base;
		Facts.DiskSummary = &LegacySame;
		TestTrue(TEXT("(b) holds with matching stat and hashes, legacy included"), AuditIdentity::ClauseBEntry(Facts));
		FIdentityFacts Snapshot = Facts;
		Snapshot.bPostInitWitness = false;
		TestFalse(TEXT("(b) needs a post-init witness"), AuditIdentity::ClauseBEntry(Snapshot));
		FIdentityFacts Moved = Facts;
		Moved.CurrentStat = StatB;
		TestFalse(TEXT("(b) fails for another stat"), AuditIdentity::ClauseBEntry(Moved));
		FIdentityFacts NoStat = Facts;
		NoStat.CurrentStat.Reset();
		TestFalse(TEXT("(b) fails without a stat"), AuditIdentity::ClauseBEntry(NoStat));
		FIdentityFacts Restamped = Facts;
		Restamped.InMemorySavedHash = HashTwo;
		TestFalse(TEXT("(b) fails when memory was re-stamped"), AuditIdentity::ClauseBEntry(Restamped));
		FIdentityFacts DiskDiffers = Facts;
		DiskDiffers.DiskSummary = &LegacyOther;
		TestFalse(TEXT("(b) fails when the disk hash differs"), AuditIdentity::ClauseBEntry(DiskDiffers));
		FIdentityFacts NoSummary = Facts;
		NoSummary.DiskSummary = nullptr;
		TestFalse(TEXT("(b) for an entry needs the disk summary"), AuditIdentity::ClauseBEntry(NoSummary));
		TestTrue(TEXT("(b) for a dependency is stat only"), AuditIdentity::ClauseBDependency(NoSummary));
		FIdentityFacts DepMoved = NoSummary;
		DepMoved.CurrentStat = StatB;
		TestFalse(TEXT("(b) for a dependency fails for another stat"), AuditIdentity::ClauseBDependency(DepMoved));
	}

	// (c)
	{
		FIdentityFacts Facts = Base;
		Facts.bPostInitWitness = false;
		Facts.CurrentStat.Reset();
		Facts.bOpenLoaderLocksFile = true;
		Facts.CurrentLinker = FakeLinker(0x1000);
		Facts.bCurrentLinkerHasLoader = true;
		Facts.bCurrentLinkerMatchesFile = true;
		TestTrue(TEXT("(c) holds for the recorded linker with its loader, snapshot included"), AuditIdentity::ClauseC(Facts));
		FIdentityFacts OtherFile = Facts;
		OtherFile.bCurrentLinkerMatchesFile = false;
		TestFalse(TEXT("(c) needs the linker to read the file being judged"), AuditIdentity::ClauseC(OtherFile));
		FIdentityFacts Unlocked = Facts;
		Unlocked.bOpenLoaderLocksFile = false;
		TestFalse(TEXT("(c) needs a loader that locks the file"), AuditIdentity::ClauseC(Unlocked));
		FIdentityFacts OtherLinker = Facts;
		OtherLinker.CurrentLinker = FakeLinker(0x2000);
		TestFalse(TEXT("(c) needs the recorded linker"), AuditIdentity::ClauseC(OtherLinker));
		FIdentityFacts NoLinker = Facts;
		NoLinker.CurrentLinker = nullptr;
		TestFalse(TEXT("(c) needs a linker"), AuditIdentity::ClauseC(NoLinker));
		FIdentityFacts NoLoader = Facts;
		NoLoader.bCurrentLinkerHasLoader = false;
		TestFalse(TEXT("(c) needs the loader still attached"), AuditIdentity::ClauseC(NoLoader));
		FIdentityFacts Reused = Facts;
		Reused.InMemorySavedHash = HashTwo;
		TestFalse(TEXT("(c) fails when a new linker re-stamped the hash at the same address"), AuditIdentity::ClauseC(Reused));
	}

	// Evaluate.
	{
		FIdentityFacts NoRecord = Base;
		NoRecord.Record = nullptr;
		NoRecord.DiskSummary = &ContentOther;
		TestTrue(TEXT("No record is unverifiable"), AuditIdentity::Evaluate(NoRecord, false) == EVerdict::Unverifiable);

		FIdentityFacts Entry = Base;
		Entry.DiskSummary = &LegacySame;
		TestTrue(TEXT("An unchanged entry verifies"), AuditIdentity::Evaluate(Entry, false) == EVerdict::Verified);

		FLoadWitness Relinked = Record;
		Relinked.bRelinked = true;
		FIdentityFacts RelinkedFacts = Base;
		RelinkedFacts.Record = &Relinked;
		RelinkedFacts.bOpenLoaderLocksFile = true;
		RelinkedFacts.CurrentLinker = FakeLinker(0x1000);
		RelinkedFacts.bCurrentLinkerHasLoader = true;
		TestTrue(TEXT("Relinked, unread: the summary decides the reason"), AuditIdentity::Evaluate(RelinkedFacts, true) == EVerdict::NeedsSummary);
		RelinkedFacts.DiskSummary = &ContentSame;
		TestTrue(TEXT("Relinked beats every clause, even (a) and (c)"), AuditIdentity::Evaluate(RelinkedFacts, true) == EVerdict::Unverifiable);
		RelinkedFacts.DiskSummary = &ContentOther;
		TestTrue(TEXT("Relinked with another disk hash is changed"), AuditIdentity::Evaluate(RelinkedFacts, true) == EVerdict::Changed);

		FIdentityFacts Dependency = Base;
		Dependency.CurrentStat = StatB;
		TestTrue(TEXT("A dependency that fails (b) and (c) needs its summary"), AuditIdentity::Evaluate(Dependency, true) == EVerdict::NeedsSummary);
		Dependency.DiskSummary = &ContentSame;
		TestTrue(TEXT("Then (a) can verify it"), AuditIdentity::Evaluate(Dependency, true) == EVerdict::Verified);
		Dependency.DiskSummary = &LegacySame;
		TestTrue(TEXT("A legacy GUID that matches proves nothing"), AuditIdentity::Evaluate(Dependency, true) == EVerdict::Unverifiable);
		Dependency.DiskSummary = &LegacyOther;
		TestTrue(TEXT("A legacy GUID that differs is a change"), AuditIdentity::Evaluate(Dependency, true) == EVerdict::Changed);
		Dependency.DiskSummary = &Invalid;
		TestTrue(TEXT("An invalid summary proves nothing"), AuditIdentity::Evaluate(Dependency, true) == EVerdict::Unverifiable);

		// The plan's table: pre-init residents with no loader.
		FIdentityFacts PreInit = Base;
		PreInit.bPostInitWitness = false;
		PreInit.DiskSummary = &ContentSame;
		TestTrue(TEXT("5.6+ non-legacy pre-init without a loader: (a)"), AuditIdentity::Evaluate(PreInit, false) == EVerdict::Verified);
		PreInit.DiskSummary = &LegacySame;
		TestTrue(TEXT("Legacy pre-init without a loader: deferred"), AuditIdentity::Evaluate(PreInit, false) == EVerdict::Unverifiable);
		PreInit.bOpenLoaderLocksFile = true;
		PreInit.CurrentLinker = FakeLinker(0x1000);
		PreInit.bCurrentLinkerHasLoader = true;
		PreInit.bCurrentLinkerMatchesFile = true;
		TestTrue(TEXT("Legacy pre-init with its loader attached: (c)"), AuditIdentity::Evaluate(PreInit, false) == EVerdict::Verified);

		// A read summary that proves a change beats every clause.
		PreInit.DiskSummary = &LegacyOther;
		TestTrue(TEXT("(c) does not hide a disk hash that differs"), AuditIdentity::Evaluate(PreInit, false) == EVerdict::Changed);
		FIdentityFacts StatOnly = Base;
		StatOnly.DiskSummary = &ContentOther;
		TestTrue(TEXT("Nor does a dependency's matching stat"), AuditIdentity::Evaluate(StatOnly, true) == EVerdict::Changed);
		StatOnly.DiskSummary = &Invalid;
		TestTrue(TEXT("An invalid summary proves no change"), AuditIdentity::Evaluate(StatOnly, true) == EVerdict::Verified);
	}

	// Clause (c)'s environment follows file.allowdeleteopenfiles at runtime (5.7+).
	if (IConsoleVariable* AllowDelete = IConsoleManager::Get().FindConsoleVariable(TEXT("file.allowdeleteopenfiles")))
	{
		const bool bWas = AllowDelete->GetBool();
		AllowDelete->Set(1, ECVF_SetByCode);
		const bool bLocksWithDelete = AuditIdentity::OpenLoaderLocksFile();
		AllowDelete->Set(bWas ? 1 : 0, ECVF_SetByCode);
		TestFalse(TEXT("Share-delete opens disable (c)"), bLocksWithDelete);
	}
#if !PLATFORM_WINDOWS
	TestFalse(TEXT("(c) is Windows only"), AuditIdentity::OpenLoaderLocksFile());
#endif
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditGateTest, "Fathom.Audit.Gate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditGateTest::RunTest(const FString& Parameters)
{
	const FString Dir = MakeTestDir(TEXT("FathomGate"));
	const FString OtherDir = MakeTestDir(TEXT("FathomGate"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*Dir, false, true);
		IFileManager::Get().DeleteDirectory(*OtherDir, false, true);
	};

	// The target, an entry that will depend on it, and a second revision of
	// the target: same asset name, other content, saved in another folder.
	const FName Target = SaveCurvePackage(Dir, TEXT("GateTarget"), 1.0f);
	const FName EntryPackage = SaveCurvePackage(Dir, TEXT("GateEntry"), 3.0f);
	const FName Revision = SaveCurvePackage(OtherDir, TEXT("GateTarget"), 2.0f);
	if (!TestFalse(TEXT("Saved the test packages"), Target.IsNone() || EntryPackage.IsNone() || Revision.IsNone()))
	{
		return false;
	}
	const FString TargetFile = FileFor(Target);
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	if (!TestNull(TEXT("The saved packages left memory"), FindPackage(nullptr, *Target.ToString())))
	{
		return false;
	}

	// Witness Fathom's own way: OnEndLoadPackage, around a real load.
	FExternalChangeState State = MakeTestState();
	const FDelegateHandle EndLoadHandle = FCoreUObjectDelegates::OnEndLoadPackage.AddLambda(
		[&State](const FEndLoadPackageContext& Context) { State.HandleEndLoad(Context.LoadedPackages); });
	UPackage* TargetPkg = nullptr;
	ON_SCOPE_EXIT
	{
		FCoreUObjectDelegates::OnEndLoadPackage.Remove(EndLoadHandle);
		if (TargetPkg != nullptr)
		{
			ResetLoaders(TargetPkg);
			ReleasePackage(TargetPkg);
		}
	};

	State.BeginCapture();
	TargetPkg = LoadPackage(nullptr, *Target.ToString(), LOAD_None);
	const FLoadCapture Captured = State.EndCapture();
	if (!TestNotNull(TEXT("Loaded the target"), TargetPkg))
	{
		return false;
	}
	TestTrue(TEXT("The load's end-load was captured"), Captured.Packages.Contains(TWeakObjectPtr<UPackage>(TargetPkg)));
	TestTrue(TEXT("A first load relinks nothing resident"), Captured.RelinkedResidents.IsEmpty());

	const FWitnessLookup Witness = State.FindRecord(TargetPkg);
	if (!TestNotNull(TEXT("The end-load recorded a witness"), Witness.Record))
	{
		return false;
	}
	const FAuditFileStat OriginalStat = Witness.Record->Stat;
	TestTrue(TEXT("A post-init witness"), Witness.bPostInit);
	TestTrue(TEXT("It records the file's stat"), FAuditFileStat::Read(TargetFile) == OriginalStat);
	TestTrue(TEXT("It records the in-memory saved hash"), Witness.Record->SavedHash == TargetPkg->GetSavedHash());
	TestTrue(TEXT("Which is the file's summary hash"), Witness.Record->SavedHash == AuditPackageRead::ReadSummaryFromFile(TargetFile).SavedHash);
	const bool bHadLinker = FLinkerLoad::FindExistingLinkerForPackage(TargetPkg) != nullptr;
#if PLATFORM_WINDOWS
	// (c)'s premise, which every editor load on Windows has to meet.
	TestTrue(TEXT("A loaded package keeps its linker"), bHadLinker);
#endif
	if (bHadLinker)
	{
		TestTrue(TEXT("A loaded, linked, witnessed package qualifies for the loader reset"), State.QualifiesForLoaderReset(TargetPkg));
		{
			// Only clean post-init witnesses with a known stat are reset.
			FExternalChangeState SnapshotOnly = MakeTestState();
			SnapshotOnly.RecordSnapshot(TargetPkg, TargetPkg->GetSavedHash(), FLinkerLoad::FindExistingLinkerForPackage(TargetPkg));
			TestFalse(TEXT("A snapshot record does not qualify"), SnapshotOnly.QualifiesForLoaderReset(TargetPkg));
			State.MarkRelinked(TargetPkg);
			TestFalse(TEXT("A relinked record does not qualify"), State.QualifiesForLoaderReset(TargetPkg));
			State.RecordLoadedPathSave(TargetPkg, TOptional<FAuditFileStat>(), TargetPkg->GetSavedHash(), FLinkerLoad::FindExistingLinkerForPackage(TargetPkg));
			TestFalse(TEXT("A record with no stat does not qualify"), State.QualifiesForLoaderReset(TargetPkg));
			State.HandleLoadedPathSave(TargetPkg, TargetFile);
			TestTrue(TEXT("A save makes it qualify again"), State.QualifiesForLoaderReset(TargetPkg));
		}

		// (c) on a real load: the end-load recorded the linker the package still has.
		const FIdentityFacts Live = State.MakeFacts(TargetPkg, TargetFile, FAuditFileStat::Read(TargetFile), nullptr, /*bOpenLoaderLocksFile*/ true);
		TestTrue(TEXT("The witness recorded the current linker"), Live.CurrentLinker == Witness.Record->Linker);
		TestTrue(TEXT("The linker reads the target's file"), Live.bCurrentLinkerMatchesFile);
		TestEqual(TEXT("(c) holds exactly when the loader is open"), AuditIdentity::ClauseC(Live), Live.bCurrentLinkerHasLoader);
		const FIdentityFacts Elsewhere = State.MakeFacts(TargetPkg, FileFor(Revision), FAuditFileStat::Read(FileFor(Revision)), nullptr, true);
		TestFalse(TEXT("The linker does not vouch for another file"), Elsewhere.bCurrentLinkerMatchesFile || AuditIdentity::ClauseC(Elsewhere));

#if PLATFORM_WINDOWS
		TestTrue(TEXT("The loader stays open after the load"), Live.bCurrentLinkerHasLoader);
		// An open loader keeps an external tool from writing the file.
		if (AuditIdentity::OpenLoaderLocksFile())
		{
			TestTrue(TEXT("The open loader blocks overwriting the file"),
				IFileManager::Get().Copy(*TargetFile, *FileFor(Revision), /*bReplace*/ true) != COPY_OK);
			TestTrue(TEXT("And the file is untouched"), FAuditFileStat::Read(TargetFile) == OriginalStat);
		}
		else
		{
			AddInfo(TEXT("Open loaders do not lock files in this configuration; skipped the overwrite check"));
		}
#endif

		// A save to another path keeps the linker, which then vouches for nothing.
		State.HandleLoadedPathSave(TargetPkg, FileFor(Revision));
		TestNull(TEXT("A save elsewhere records no linker"), State.FindRecord(TargetPkg).Record->Linker);
		State.HandleLoadedPathSave(TargetPkg, TargetFile);
		TestTrue(TEXT("A save to the linker's own file records it"), State.FindRecord(TargetPkg).Record->Linker == Live.CurrentLinker);
	}
	else
	{
		AddInfo(TEXT("After the load: no linker attached"));
	}

	FReauditWalkCache Cache;
	FReauditGateInputs Inputs(State, IAssetRegistry::GetChecked(), Cache);
	Inputs.bOpenLoaderLocksFile = AuditIdentity::OpenLoaderLocksFile();
	TSet<FName> Unloadable;
	Inputs.IsUnloadable = [&Unloadable](FName Package) { return Unloadable.Contains(Package); };

	// The resident entry, unchanged: verified, and still so after a load.
	FStaleCheckEntry TargetEntry;
	if (!TestTrue(TEXT("Read the target from disk"), MakeEntryFromDisk(Target, TargetEntry, [](FDiskPackageInfo&) {})))
	{
		return false;
	}
	const FReauditGateResult Unchanged = ReauditGate::CheckBeforeLoad(TargetEntry, Inputs);
	TestTrue(TEXT("An unchanged resident entry proceeds"), Unchanged.Outcome == EReauditGateOutcome::Proceed);
	TestTrue(TEXT("And is listed as verified"),
		Unchanged.Verified.ContainsByPredicate([Target](const FReauditVerifiedResident& V) { return V.Package == Target; }));
	FString Reason;
	TestTrue(TEXT("Nothing changed, so it re-validates"), ReauditGate::RevalidateAfterLoad(Unchanged, FLoadCapture(), State, Reason));
	{
		FLoadCapture RelinkedOther;
		RelinkedOther.RelinkedResidents.Add(FName(TEXT("/Temp/FathomGate/NotWalked")));
		TestFalse(TEXT("A resident the load relinked fails re-validation, walked or not"),
			ReauditGate::RevalidateAfterLoad(Unchanged, RelinkedOther, State, Reason));
	}

	// A relink makes it unverifiable; disk still matches, so not changed.
	State.MarkRelinked(TargetPkg);
	{
		const FReauditGateResult Relinked = ReauditGate::CheckBeforeLoad(TargetEntry, Inputs);
		TestTrue(TEXT("A relinked resident entry is deferred"), Relinked.Outcome == EReauditGateOutcome::Deferred);
		TestTrue(TEXT("As unverifiable"), Relinked.Deferral.Reason == EReauditDeferReason::Unverifiable);
		TestEqual(TEXT("Blocked by itself"), Relinked.Deferral.BlockingPackage, Target);
		TestFalse(TEXT("A relink during the load fails re-validation"), ReauditGate::RevalidateAfterLoad(Unchanged, FLoadCapture(), State, Reason));
	}
	State.HandleLoadedPathSave(TargetPkg, TargetFile);

	// The walk: a non-resident entry whose disk data imports the target.
	FStaleCheckEntry Dependent;
	if (!TestTrue(TEXT("Read the entry from disk"), MakeEntryFromDisk(EntryPackage, Dependent,
		[Target](FDiskPackageInfo& Disk) { Disk.Dependencies.Add(Target); })))
	{
		return false;
	}
	{
		const FReauditGateResult Result = ReauditGate::CheckBeforeLoad(Dependent, Inputs);
		TestTrue(TEXT("A clean resident dependency lets the entry proceed"), Result.Outcome == EReauditGateOutcome::Proceed);
		TestTrue(TEXT("The dependency is in the closure"), Result.Closure.Contains(Target));
		TestFalse(TEXT("Script packages are not"), Result.Closure.ContainsByPredicate(
			[](FName Package) { return FPackageName::IsScriptPackage(Package.ToString()); }));
		TestTrue(TEXT("The dependency was verified"),
			Result.Verified.ContainsByPredicate([Target](const FReauditVerifiedResident& V) { return V.Package == Target; }));
	}

	Unloadable.Add(Target);
	{
		const FReauditGateResult Result = ReauditGate::CheckBeforeLoad(Dependent, Inputs);
		TestTrue(TEXT("An unloadable package in the closure skips the entry"), Result.Outcome == EReauditGateOutcome::SkippedLoadGuard);
		TestEqual(TEXT("Naming it"), Result.SkippedPackage, Target);
	}
	Unloadable.Reset();

	TargetPkg->SetDirtyFlag(true);
	{
		const FReauditGateResult Result = ReauditGate::CheckBeforeLoad(Dependent, Inputs);
		TestTrue(TEXT("A dirty dependency defers"), Result.Outcome == EReauditGateOutcome::Deferred);
		TestTrue(TEXT("As dependency-dirty"), Result.Deferral.Reason == EReauditDeferReason::DependencyDirty);
		TestEqual(TEXT("Blocked by the dependency"), Result.Deferral.BlockingPackage, Target);
	}
	TargetPkg->SetDirtyFlag(false);

	// A resident witnessed dependency with no file to compare against: no
	// retry can help, so it defers.
	{
		const FString Unmounted = FString::Printf(TEXT("/FathomUnmounted%s/Dep"), *FGuid::NewGuid().ToString());
		UPackage* const NoFile = MakeMemoryPackage(Unmounted);
		ON_SCOPE_EXIT { ReleasePackage(NoFile); };
		NoFile->SetDirtyFlag(false);
		State.RecordEndLoad(NoFile, TOptional<FAuditFileStat>(), FIoHash(), nullptr);
		FStaleCheckEntry WithUnmounted = Dependent;
		FDiskPackageInfo Disk = *Dependent.Disk;
		Disk.Dependencies.Add(NoFile->GetFName());
		WithUnmounted.Disk = MakeShared<const FDiskPackageInfo>(MoveTemp(Disk));
		TestTrue(TEXT("The unmounted package has no file path"), AuditIdentity::GetPackageFilePath(NoFile).IsEmpty());
		const FReauditGateResult Result = ReauditGate::CheckBeforeLoad(WithUnmounted, Inputs);
		TestTrue(TEXT("A dependency with no file defers"), Result.Outcome == EReauditGateOutcome::Deferred);
		TestTrue(TEXT("As unverifiable"), Result.Deferral.Reason == EReauditDeferReason::Unverifiable);
		TestEqual(TEXT("Blocked by it"), Result.Deferral.BlockingPackage, NoFile->GetFName());
	}

	// A garbage dependency is not resident.
	{
		UPackage* const Doomed = MakeMemoryPackage(Target.ToString() + TEXT("Doomed"));
		Doomed->SetDirtyFlag(true);
		FStaleCheckEntry WithDoomed = Dependent;
		FDiskPackageInfo Disk = *Dependent.Disk;
		Disk.Dependencies.Add(Doomed->GetFName());
		WithDoomed.Disk = MakeShared<const FDiskPackageInfo>(MoveTemp(Disk));
		TestTrue(TEXT("A live dirty dependency defers"),
			ReauditGate::CheckBeforeLoad(WithDoomed, Inputs).Outcome == EReauditGateOutcome::Deferred);
		ReleasePackage(Doomed);
		TestTrue(TEXT("Once garbage, it is ignored"),
			ReauditGate::CheckBeforeLoad(WithDoomed, Inputs).Outcome == EReauditGateOutcome::Proceed);
	}

	// A relinked dependency needs its summary, read once per (package, stat).
	State.MarkRelinked(TargetPkg);
	{
		const int32 ReadsBefore = Cache.NumSummaryReads;
		const FReauditGateResult First = ReauditGate::CheckBeforeLoad(Dependent, Inputs);
		TestTrue(TEXT("A relinked dependency defers"), First.Outcome == EReauditGateOutcome::Deferred);
		TestTrue(TEXT("As unverifiable, the file being the same"), First.Deferral.Reason == EReauditDeferReason::Unverifiable);
		TestEqual(TEXT("Blocked by the dependency"), First.Deferral.BlockingPackage, Target);
		TestEqual(TEXT("Its summary was read"), Cache.NumSummaryReads, ReadsBefore + 1);
		ReauditGate::CheckBeforeLoad(Dependent, Inputs);
		TestEqual(TEXT("And cached for the same stat"), Cache.NumSummaryReads, ReadsBefore + 1);
	}
	State.HandleLoadedPathSave(TargetPkg, TargetFile);

	// Change the file under the resident package. Its loader has to let go first,
	// as PR3b makes it.
	ResetLoaders(TargetPkg);
	TestFalse(TEXT("A package without a linker does not qualify for the reset"), State.QualifiesForLoaderReset(TargetPkg));
	if (!TestTrue(TEXT("Replaced the target's file with another revision"),
		IFileManager::Get().Copy(*TargetFile, *FileFor(Revision), /*bReplace*/ true) == COPY_OK))
	{
		return false;
	}
	// Copies within one clock tick could share a write time; the size settles it.
	const TOptional<FAuditFileStat> NewStat = FAuditFileStat::Read(TargetFile);
	TestTrue(TEXT("The replaced file has a new stat"), NewStat.IsSet() && *NewStat != OriginalStat);

	{
		FStaleCheckEntry Changed;
		if (TestTrue(TEXT("Read the replaced target from disk"), MakeEntryFromDisk(Target, Changed, [](FDiskPackageInfo&) {})))
		{
			const FReauditGateResult Result = ReauditGate::CheckBeforeLoad(Changed, Inputs);
			TestTrue(TEXT("A resident entry whose file changed is deferred, not loaded (bug 4)"), Result.Outcome == EReauditGateOutcome::Deferred);
			TestTrue(TEXT("As changed"), Result.Deferral.Reason == EReauditDeferReason::Changed);
			TestEqual(TEXT("Blocked by itself"), Result.Deferral.BlockingPackage, Target);

			// Phase 2's read is stale once the file moves again.
			IFileManager::Get().SetTimeStamp(*TargetFile, FDateTime::UtcNow() + FTimespan::FromDays(1));
			TestTrue(TEXT("A file that moved since its read retries"),
				ReauditGate::CheckBeforeLoad(Changed, Inputs).Outcome == EReauditGateOutcome::Retry);
		}
	}
	{
		const int32 ReadsBefore = Cache.NumSummaryReads;
		const FReauditGateResult Result = ReauditGate::CheckBeforeLoad(Dependent, Inputs);
		TestTrue(TEXT("A changed resident dependency defers the entry"), Result.Outcome == EReauditGateOutcome::Deferred);
		TestTrue(TEXT("As changed"), Result.Deferral.Reason == EReauditDeferReason::Changed);
		TestEqual(TEXT("Blocked by the dependency"), Result.Deferral.BlockingPackage, Target);
		TestEqual(TEXT("A new stat reads the summary again"), Cache.NumSummaryReads, ReadsBefore + 1);
	}

	// An entry that is not resident, with no resident dependencies, proceeds.
	{
		FStaleCheckEntry Alone;
		if (TestTrue(TEXT("Read the entry again"), MakeEntryFromDisk(EntryPackage, Alone, [](FDiskPackageInfo&) {})))
		{
			const FReauditGateResult Result = ReauditGate::CheckBeforeLoad(Alone, Inputs);
			TestTrue(TEXT("A non-resident entry with no resident dependencies proceeds"), Result.Outcome == EReauditGateOutcome::Proceed);
			TestTrue(TEXT("Nothing to re-validate"), Result.Verified.IsEmpty());
		}
	}

	// Phase 2 found no package data: retry, never a load.
	{
		FStaleCheckEntry NoData = Dependent;
		NoData.Disk.Reset();
		TestTrue(TEXT("An entry without disk data retries"), ReauditGate::CheckBeforeLoad(NoData, Inputs).Outcome == EReauditGateOutcome::Retry);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditBenignRelinkTest, "Fathom.Audit.BenignRelink",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditBenignRelinkTest::RunTest(const FString& Parameters)
{
	// What PR3b's reset costs a later entry: A imports B, B's loader is reset,
	// then C imports B. B must come back through a relink from the same file,
	// which is benign and keeps its witness clean.
	const FString Dir = MakeTestDir(TEXT("FathomBenignRelink"));
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };

	const FName B = SaveCurvePackage(Dir, TEXT("RelinkShared"), 1.0f);
	if (!TestFalse(TEXT("Saved the shared package"), B.IsNone()))
	{
		return false;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	FName A;
	FName C;
	{
		UPackage* const Shared = LoadPackage(nullptr, *B.ToString(), LOAD_None);
		UObject* const SharedAsset = Shared != nullptr ? Shared->FindAssetInPackage() : nullptr;
		if (!TestNotNull(TEXT("Loaded the shared package to reference it"), SharedAsset))
		{
			return false;
		}
		A = SaveRedirectorPackage(Dir, TEXT("RelinkFirst"), SharedAsset);
		C = SaveRedirectorPackage(Dir, TEXT("RelinkSecond"), SharedAsset);
		ResetLoaders(Shared);
		ReleasePackage(Shared);
	}
	if (!TestFalse(TEXT("Saved the importing packages"), A.IsNone() || C.IsNone()))
	{
		return false;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	if (!TestNull(TEXT("The shared package left memory"), FindPackage(nullptr, *B.ToString())))
	{
		return false;
	}

	FExternalChangeState State = MakeTestState();
	const FDelegateHandle EndLoadHandle = FCoreUObjectDelegates::OnEndLoadPackage.AddLambda(
		[&State](const FEndLoadPackageContext& Context) { State.HandleEndLoad(Context.LoadedPackages); });
	TArray<UPackage*> Loaded;
	ON_SCOPE_EXIT
	{
		FCoreUObjectDelegates::OnEndLoadPackage.Remove(EndLoadHandle);
		for (UPackage* Package : Loaded)
		{
			// ResetLoaders(nullptr) would reset every loader.
			if (Package != nullptr)
			{
				ResetLoaders(Package);
				ReleasePackage(Package);
			}
		}
	};

	Loaded.Add(LoadPackage(nullptr, *A.ToString(), LOAD_None));
	UPackage* const SharedPkg = FindPackage(nullptr, *B.ToString());
	if (!TestNotNull(TEXT("Loading A pulled in B"), SharedPkg))
	{
		return false;
	}
	Loaded.Add(SharedPkg);
	const FWitnessLookup Before = State.FindRecord(SharedPkg);
	if (!TestTrue(TEXT("B has a clean post-init witness"), Before.Record != nullptr && Before.bPostInit && !Before.Record->bRelinked))
	{
		return false;
	}

	// The gate's view of B before C's load, as it would verify it.
	FReauditGateResult Gate;
	FReauditVerifiedResident& Verified = Gate.Verified.AddDefaulted_GetRef();
	Verified.Package = B;
	Verified.Pkg = SharedPkg;
	Verified.bPostInit = true;
	Verified.Path = FileFor(B);
	Verified.Stat = FAuditFileStat::Read(Verified.Path);

	ResetLoaders(SharedPkg);
	TestNull(TEXT("B's linker is gone"), FLinkerLoad::FindExistingLinkerForPackage(SharedPkg));

	const int32 BenignBefore = State.GetNumBenignRelinks();
	State.BeginCapture();
	Loaded.Add(LoadPackage(nullptr, *C.ToString(), LOAD_None));
	const FLoadCapture Capture = State.EndCapture();
	TestNotNull(TEXT("Loaded C"), Loaded.Last());

	TestTrue(TEXT("B's end-load fired during C's load"), Capture.Packages.Contains(TWeakObjectPtr<UPackage>(SharedPkg)));
	TestEqual(TEXT("As a benign relink"), State.GetNumBenignRelinks(), BenignBefore + 1);
	const FWitnessLookup After = State.FindRecord(SharedPkg);
	TestTrue(TEXT("B's witness is still clean"), After.Record != nullptr && After.bPostInit && !After.Record->bRelinked);
	TestTrue(TEXT("Nothing resident was relinked to another file"), Capture.RelinkedResidents.IsEmpty());
	FString Reason;
	TestTrue(TEXT("Re-validation passes"), ReauditGate::RevalidateAfterLoad(Gate, Capture, State, Reason));
	if (!Reason.IsEmpty())
	{
		AddInfo(Reason);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditWalkCacheTest, "Fathom.Audit.WalkCache",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditWalkCacheTest::RunTest(const FString& Parameters)
{
	const FString Dir = MakeTestDir(TEXT("FathomWalkCache"));
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };
	const FName Package = SaveCurvePackage(Dir, TEXT("CachedSummary"), 1.0f);
	if (!TestFalse(TEXT("Saved a package"), Package.IsNone()))
	{
		return false;
	}
	const FString File = FileFor(Package);

	FReauditWalkCache Cache;
	FAuditPackageSummary Summary;
	const FAuditFileStat Stat = FAuditFileStat::Read(File).Get(FAuditFileStat());
	TestTrue(TEXT("Reads a summary at the current stat"), Cache.GetSummary(Package, File, Stat, Summary) && Summary.bValid);
	TestEqual(TEXT("One read"), Cache.NumSummaryReads, 1);
	TestTrue(TEXT("The same stat is served from the cache"), Cache.GetSummary(Package, File, Stat, Summary));
	TestEqual(TEXT("Still one read"), Cache.NumSummaryReads, 1);

	// A caller holding a stat the file no longer has gets a failure: a retry.
	IFileManager::Get().SetTimeStamp(*File, FDateTime::UtcNow() + FTimespan::FromDays(1));
	TestFalse(TEXT("A stat the file no longer has fails"), Cache.GetSummary(Package, File, MakeStat(Stat.Size, Stat.ModificationTime.GetTicks() + 1), Summary));
	const FAuditFileStat Moved = FAuditFileStat::Read(File).Get(FAuditFileStat());
	TestTrue(TEXT("The new stat reads again"), Cache.GetSummary(Package, File, Moved, Summary));
	TestEqual(TEXT("Keyed by stat: a second real read"), Cache.NumSummaryReads, 3);

	// An invalid file is a failure and is not cached.
	const FString Broken = Dir / TEXT("Broken.uasset");
	TArray<uint8> Bytes;
	Bytes.Init(0, 64);
	FFileHelper::SaveArrayToFile(Bytes, *Broken);
	const FAuditFileStat BrokenStat = FAuditFileStat::Read(Broken).Get(FAuditFileStat());
	TestFalse(TEXT("An invalid summary fails"), Cache.GetSummary(FName(TEXT("/Temp/Broken")), Broken, BrokenStat, Summary));
	TestFalse(TEXT("And is not cached"), Cache.GetSummary(FName(TEXT("/Temp/Broken")), Broken, BrokenStat, Summary));
	TestEqual(TEXT("Both went to disk"), Cache.NumSummaryReads, 5);

	// Registry closures are cached until invalidated; summaries survive that.
	{
		const IAssetRegistry& Registry = IAssetRegistry::GetChecked();
		const int32 QueriesBefore = Cache.NumRegistryQueries;
		Cache.GetRegistryClosure(Registry, Package);
		const int32 QueriesFirst = Cache.NumRegistryQueries;
		TestTrue(TEXT("A closure queries the registry"), QueriesFirst > QueriesBefore);
		Cache.GetRegistryClosure(Registry, Package);
		TestEqual(TEXT("A second closure is cached"), Cache.NumRegistryQueries, QueriesFirst);
		Cache.InvalidateRegistry();
		Cache.GetRegistryClosure(Registry, Package);
		TestTrue(TEXT("Invalidation queries again"), Cache.NumRegistryQueries > QueriesFirst);
		const int32 ReadsBefore = Cache.NumSummaryReads;
		TestTrue(TEXT("Summaries survive invalidation"), Cache.GetSummary(Package, File, Moved, Summary) && Cache.NumSummaryReads == ReadsBefore);
	}

	Cache.Reset();
	TestEqual(TEXT("Reset clears the counter"), Cache.NumSummaryReads, 0);
	TestTrue(TEXT("And the cache"), Cache.GetSummary(Package, File, Moved, Summary) && Cache.NumSummaryReads == 1);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
