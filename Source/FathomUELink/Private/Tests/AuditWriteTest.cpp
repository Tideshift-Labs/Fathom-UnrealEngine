#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Audit/AuditFileUtils.h"
#include "Audit/AuditWrite.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/SecureHash.h"

// The verified, atomic audit write path: generations, hash and stat checks,
// replace-over-existing, and the shared reader used for hashing.

namespace
{
	FString MakeTestDir()
	{
		return FPaths::ConvertRelativePathToFull(
			FPaths::AutomationTransientDir() / TEXT("FathomAuditWrite") / FGuid::NewGuid().ToString());
	}

	FString AuditWithHash(const TCHAR* Body, const TCHAR* Hash)
	{
		return FString::Printf(TEXT("# Asset\nHash: %s\n\n%s\n"), Hash, Body);
	}

	FString ReadAll(const FString& Path)
	{
		FString Out;
		FFileHelper::LoadFileToString(Out, *Path);
		return Out;
	}

	int32 CountTempFiles(const FString& Dir)
	{
		TArray<FString> Files;
		IFileManager::Get().FindFiles(Files, *(Dir / TEXT("*.tmp")), true, false);
		return Files.Num();
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditStoredHashTest, "Fathom.Audit.StoredHash",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditStoredHashTest::RunTest(const FString& Parameters)
{
	TestEqual(TEXT("Parses the Hash: line"), FAuditFileUtils::ReadStoredAuditHash(AuditWithHash(TEXT("x"), TEXT("abc123"))), FString(TEXT("abc123")));
	TestEqual(TEXT("Trims a CRLF ending"), FAuditFileUtils::ReadStoredAuditHash(TEXT("Hash: abc123\r\nmore")), FString(TEXT("abc123")));
	TestEqual(TEXT("Hash at end of content"), FAuditFileUtils::ReadStoredAuditHash(TEXT("Hash: abc123")), FString(TEXT("abc123")));
	TestTrue(TEXT("Missing Hash: line is empty"), FAuditFileUtils::ReadStoredAuditHash(TEXT("# Asset\nno hash here\n")).IsEmpty());
	TestTrue(TEXT("Hash: inside a line is ignored"), FAuditFileUtils::ReadStoredAuditHash(TEXT("# Asset\nDefault: Hash: nope\n")).IsEmpty());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditWriteGenerationTest, "Fathom.Audit.Write.Generation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditWriteGenerationTest::RunTest(const FString& Parameters)
{
	const FString Dir = MakeTestDir();
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };
	const FString Out = Dir / TEXT("Asset.md");

	const TSharedRef<FAuditWriteState> State = MakeShared<FAuditWriteState>();
	const FName Package(TEXT("/Game/Test/Asset"));

	FAuditWriteContext Older(State);
	Older.Package = Package;
	Older.Generation = State->BeginGeneration(Package);

	FAuditWriteContext Newer(State);
	Newer.Package = Package;
	Newer.Generation = State->BeginGeneration(Package);

	TestTrue(TEXT("Newer generation writes"), AuditWrite::WriteVerified(TEXT("newer"), Out, Newer));
	TestFalse(TEXT("Older generation is rejected"), AuditWrite::WriteVerified(TEXT("older"), Out, Older));
	TestEqual(TEXT("Newer content survives"), ReadAll(Out), FString(TEXT("newer")));
	TestEqual(TEXT("No temp files left"), CountTempFiles(Dir), 0);

	State->bShuttingDown = true;
	TestFalse(TEXT("Nothing is written after shutdown"), AuditWrite::WriteVerified(TEXT("late"), Out, Newer));
	TestEqual(TEXT("Content unchanged after shutdown"), ReadAll(Out), FString(TEXT("newer")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditWriteExpectedHashTest, "Fathom.Audit.Write.ExpectedHash",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditWriteExpectedHashTest::RunTest(const FString& Parameters)
{
	const FString Dir = MakeTestDir();
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };
	const FString Out = Dir / TEXT("Asset.md");
	const FString Source = Dir / TEXT("Asset.uasset");
	FFileHelper::SaveStringToFile(TEXT("rev1"), *Source);

	const TSharedRef<FAuditWriteState> State = MakeShared<FAuditWriteState>();
	const FName Package(TEXT("/Game/Test/Asset"));

	{
		FAuditWriteContext Ctx(State);
		Ctx.Package = Package;
		Ctx.Generation = State->BeginGeneration(Package);
		Ctx.ExpectedHash = TEXT("aaaa");
		TestFalse(TEXT("Mismatching hash is rejected"), AuditWrite::WriteVerified(AuditWithHash(TEXT("x"), TEXT("bbbb")), Out, Ctx));
		TestFalse(TEXT("Nothing written on mismatch"), IFileManager::Get().FileExists(*Out));
		TestEqual(TEXT("No temp file left on mismatch"), CountTempFiles(Dir), 0);
	}
	{
		FAuditWriteContext Ctx(State);
		Ctx.Package = Package;
		Ctx.Generation = State->BeginGeneration(Package);
		Ctx.ExpectedHash = TEXT("AAAA");
		TestTrue(TEXT("Matching hash writes (case-insensitive)"), AuditWrite::WriteVerified(AuditWithHash(TEXT("x"), TEXT("aaaa")), Out, Ctx));
	}
	{
		FAuditWriteContext Ctx(State);
		Ctx.Package = Package;
		Ctx.Generation = State->BeginGeneration(Package);
		Ctx.SourcePath = Source;
		Ctx.Stat = FAuditFileStat::Read(Source);
		TestTrue(TEXT("Source is statted"), Ctx.Stat.IsSet());

		FFileHelper::SaveStringToFile(TEXT("rev2 is longer"), *Source);
		TestFalse(TEXT("Changed source stat is rejected"), AuditWrite::WriteVerified(TEXT("stale"), Out, Ctx));
		TestEqual(TEXT("Temp file deleted on stat mismatch"), CountTempFiles(Dir), 0);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditWriteAtomicTest, "Fathom.Audit.Write.Atomic",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditWriteAtomicTest::RunTest(const FString& Parameters)
{
	const FString Dir = MakeTestDir();
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };
	const FString Out = Dir / TEXT("Asset.md");

	TestTrue(TEXT("Creates the file"), AuditWrite::WriteAtomic(TEXT("one"), Out));
	TestTrue(TEXT("Replaces an existing file"), AuditWrite::WriteAtomic(TEXT("two"), Out));
	TestEqual(TEXT("Has the new content"), ReadAll(Out), FString(TEXT("two")));
	TestEqual(TEXT("No temp files left"), CountTempFiles(Dir), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditTempSweepTest, "Fathom.Audit.Write.TempSweep",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditTempSweepTest::RunTest(const FString& Parameters)
{
	const FString Dir = MakeTestDir();
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };
	const FString OldTmp = Dir / TEXT("Asset.md.1.1.tmp");
	const FString NewTmp = Dir / TEXT("Asset.md.1.2.tmp");
	const FString Unrelated = Dir / TEXT("Other.tmp");
	FFileHelper::SaveStringToFile(TEXT("x"), *OldTmp);
	FFileHelper::SaveStringToFile(TEXT("x"), *NewTmp);
	FFileHelper::SaveStringToFile(TEXT("x"), *Unrelated);
	IFileManager::Get().SetTimeStamp(*OldTmp, FDateTime::UtcNow() - FTimespan::FromMinutes(11.0));
	IFileManager::Get().SetTimeStamp(*Unrelated, FDateTime::UtcNow() - FTimespan::FromMinutes(11.0));

	AuditWrite::SweepStaleTempFiles(Dir, FTimespan::FromMinutes(10.0));

	TestFalse(TEXT("Old audit temp file swept"), IFileManager::Get().FileExists(*OldTmp));
	TestTrue(TEXT("Recent audit temp file kept"), IFileManager::Get().FileExists(*NewTmp));
	TestTrue(TEXT("Unrelated temp file kept"), IFileManager::Get().FileExists(*Unrelated));
	return true;
}

#if PLATFORM_WINDOWS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditSharedReadTest, "Fathom.Audit.SharedRead",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditSharedReadTest::RunTest(const FString& Parameters)
{
	const FString Dir = MakeTestDir();
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };
	const FString Held = Dir / TEXT("Held.uasset");
	const FString Other = Dir / TEXT("Other.uasset");
	FFileHelper::SaveStringToFile(TEXT("held"), *Held);
	FFileHelper::SaveStringToFile(TEXT("other"), *Other);

	TestEqual(TEXT("Hash matches the engine's"), FAuditFileUtils::ComputeFileHash(Other), LexToString(FMD5Hash::HashFile(*Other)));

	// What a source control sync does to files Fathom is hashing, and what
	// Fathom's own replace does to an audit a reader holds with share-delete.
	TUniquePtr<FArchive> HeldReader = FAuditFileUtils::OpenSharedReader(Held);
	TUniquePtr<FArchive> OtherReader = FAuditFileUtils::OpenSharedReader(Other);
	if (!TestTrue(TEXT("Shared readers open"), HeldReader.IsValid() && OtherReader.IsValid()))
	{
		return false;
	}

	TestTrue(TEXT("Can be deleted while held"), IFileManager::Get().Delete(*Held));
	TestTrue(TEXT("Can be renamed over while held"), AuditWrite::WriteAtomic(TEXT("replaced"), Other));
	HeldReader.Reset();
	OtherReader.Reset();

	TestEqual(TEXT("Replacement is in place"), ReadAll(Other), FString(TEXT("replaced")));
	return true;
}
#endif

#endif // WITH_DEV_AUTOMATION_TESTS
