#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Async/Async.h"
#include "Audit/AuditFileUtils.h"
#include "Audit/AuditWrite.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/SecureHash.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include "Windows/WindowsHWrapper.h"
#include "Windows/HideWindowsPlatformTypes.h"
#endif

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

	FAuditWriteContext MakeContext(const TSharedRef<FAuditWriteState>& State, FName Package)
	{
		FAuditWriteContext Ctx(State);
		Ctx.Package = Package;
		Ctx.Generation = State->BeginGeneration(Package);
		return Ctx;
	}

#if PLATFORM_WINDOWS
	/**
	 * Holds a file the way a reader without share-delete does. Raw Win32, because
	 * UE's own readers add share-delete when file.allowdeleteopenfiles is set.
	 */
	HANDLE OpenBlocker(const FString& Path)
	{
		return ::CreateFileW(*FPaths::ConvertRelativePathToFull(Path), GENERIC_READ, FILE_SHARE_READ,
			nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	}

	/** Runs Action on another thread after DelaySeconds, then closes Handle. */
	TFuture<void> ReleaseLater(HANDLE Handle, float DelaySeconds, TFunction<void()> Action = nullptr)
	{
		return Async(EAsyncExecution::Thread, [Handle, DelaySeconds, Action = MoveTemp(Action)]()
		{
			FPlatformProcess::Sleep(DelaySeconds);
			if (Action)
			{
				Action();
			}
			::CloseHandle(Handle);
		});
	}

	/** Sets the last-write time in raw FILETIME ticks; UE's setter rounds to seconds. */
	bool SetWriteTicks(const FString& Path, int64 Ticks)
	{
		const HANDLE Handle = ::CreateFileW(*FPaths::ConvertRelativePathToFull(Path), FILE_WRITE_ATTRIBUTES,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (Handle == INVALID_HANDLE_VALUE)
		{
			return false;
		}
		FILETIME Time;
		Time.dwLowDateTime = static_cast<DWORD>(Ticks);
		Time.dwHighDateTime = static_cast<DWORD>(Ticks >> 32);
		const BOOL bOk = ::SetFileTime(Handle, nullptr, nullptr, &Time);
		::CloseHandle(Handle);
		return bOk != 0;
	}
#endif
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditStoredHashTest, "Fathom.Audit.StoredHash",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditStoredHashTest::RunTest(const FString& Parameters)
{
	TestEqual(TEXT("Parses the Hash: line"), FAuditFileUtils::ReadStoredAuditHash(AuditWithHash(TEXT("x"), TEXT("abc123"))), FString(TEXT("abc123")));
	TestEqual(TEXT("Trims a CRLF ending"), FAuditFileUtils::ReadStoredAuditHash(TEXT("Hash: abc123\r\nmore")), FString(TEXT("abc123")));
	TestEqual(TEXT("Hash at end of content"), FAuditFileUtils::ReadStoredAuditHash(TEXT("Hash: abc123")), FString(TEXT("abc123")));
	TestEqual(TEXT("First Hash: line wins"), FAuditFileUtils::ReadStoredAuditHash(TEXT("# Asset\nHash: first\nbody\nHash: second\n")), FString(TEXT("first")));
	TestTrue(TEXT("Missing Hash: line is empty"), FAuditFileUtils::ReadStoredAuditHash(TEXT("# Asset\nno hash here\n")).IsEmpty());
	TestTrue(TEXT("Hash: inside a line is ignored"), FAuditFileUtils::ReadStoredAuditHash(TEXT("# Asset\nDefault: Hash: nope\n")).IsEmpty());

	const FString Dir = MakeTestDir();
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };
	const FString Audit = Dir / TEXT("Asset.md");
	FFileHelper::SaveStringToFile(AuditWithHash(TEXT("x"), TEXT("def456")), *Audit);
	TestEqual(TEXT("Reads the hash from a file"), FAuditFileUtils::ReadStoredAuditHashFromFile(Audit), FString(TEXT("def456")));
	TestTrue(TEXT("Missing file has no hash"), FAuditFileUtils::ReadStoredAuditHashFromFile(Dir / TEXT("Missing.md")).IsEmpty());
	AddExpectedMessagePlain(TEXT("Failed to compute hash"), ELogVerbosity::Warning);
	TestTrue(TEXT("Missing file hashes to empty"), FAuditFileUtils::ComputeFileHash(Dir / TEXT("Missing.uasset")).IsEmpty());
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

	const FAuditWriteContext Older = MakeContext(State, Package);
	const FAuditWriteContext Newer = MakeContext(State, Package);

	TestTrue(TEXT("Newer generation writes"), AuditWrite::WriteVerified(TEXT("newer"), Out, Newer));
	TestTrue(TEXT("A landed write is reported"), State->TakeLanded().Contains(Package));
	TestFalse(TEXT("Older generation is rejected"), AuditWrite::WriteVerified(TEXT("older"), Out, Older));
	TestTrue(TEXT("A superseded write is not requeued"), State->TakeRequeue().IsEmpty());
	TestEqual(TEXT("Newer content survives"), ReadAll(Out), FString(TEXT("newer")));
	TestEqual(TEXT("No temp files left"), CountTempFiles(Dir), 0);

	const FAuditWriteContext OtherPackage = MakeContext(State, FName(TEXT("/Game/Test/Other")));
	TestTrue(TEXT("Another package's dispatch does not supersede"), State->IsLatestGeneration(Package, Newer.Generation));
	TestTrue(TEXT("Generations are per package"), AuditWrite::WriteVerified(TEXT("other"), Dir / TEXT("Other.md"), OtherPackage));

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

	const TSharedRef<FAuditWriteState> State = MakeShared<FAuditWriteState>();
	const FName Package(TEXT("/Game/Test/Asset"));

	{
		FAuditWriteContext Ctx = MakeContext(State, Package);
		Ctx.ExpectedHash = TEXT("aaaa");
		TestFalse(TEXT("Mismatching hash is rejected"), AuditWrite::WriteVerified(AuditWithHash(TEXT("x"), TEXT("bbbb")), Out, Ctx));
		TestFalse(TEXT("Content without a Hash: line is rejected"), AuditWrite::WriteVerified(TEXT("# Asset\nbody\n"), Out, Ctx));
		TestFalse(TEXT("Nothing written on mismatch"), IFileManager::Get().FileExists(*Out));
		TestEqual(TEXT("No temp file on mismatch"), CountTempFiles(Dir), 0);
		const TArray<FName> Requeued = State->TakeRequeue();
		TestTrue(TEXT("A hash mismatch is requeued, once per package"), Requeued.Num() == 1 && Requeued[0] == Package);
		TestTrue(TEXT("Nothing landed"), State->TakeLanded().IsEmpty());
	}
	{
		FAuditWriteContext Ctx = MakeContext(State, Package);
		Ctx.ExpectedHash = TEXT("AAAA");
		const FString Content = AuditWithHash(TEXT("x"), TEXT("aaaa"));
		TestTrue(TEXT("Matching hash writes (case-insensitive)"), AuditWrite::WriteVerified(Content, Out, Ctx));
		TestEqual(TEXT("Matching content is in place"), ReadAll(Out), Content);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditWriteStatTest, "Fathom.Audit.Write.Stat",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditWriteStatTest::RunTest(const FString& Parameters)
{
	const FString Dir = MakeTestDir();
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };
	const FString Out = Dir / TEXT("Asset.md");
	const FString Source = Dir / TEXT("Asset.uasset");
	FFileHelper::SaveStringToFile(TEXT("rev1"), *Source);

	TestFalse(TEXT("Missing file has no stat"), FAuditFileStat::Read(Dir / TEXT("Missing.uasset")).IsSet());
	TestFalse(TEXT("Directory has no stat"), FAuditFileStat::Read(Dir).IsSet());

	const TSharedRef<FAuditWriteState> State = MakeShared<FAuditWriteState>();
	const FName Package(TEXT("/Game/Test/Asset"));

	FAuditWriteContext Ctx = MakeContext(State, Package);
	Ctx.SourcePath = Source;
	Ctx.Stat = FAuditFileStat::Read(Source);
	if (!TestTrue(TEXT("Source is statted"), Ctx.Stat.IsSet()))
	{
		return false;
	}

	TestTrue(TEXT("Unchanged source writes"), AuditWrite::WriteVerified(TEXT("fresh"), Out, Ctx));
	TestEqual(TEXT("Fresh content in place"), ReadAll(Out), FString(TEXT("fresh")));

	FFileHelper::SaveStringToFile(TEXT("rev2 is longer"), *Source);
	TestFalse(TEXT("Resized source is rejected"), AuditWrite::WriteVerified(TEXT("stale"), Out, Ctx));
	TestEqual(TEXT("Content unchanged on stat mismatch"), ReadAll(Out), FString(TEXT("fresh")));
	TestEqual(TEXT("No temp file left on stat mismatch"), CountTempFiles(Dir), 0);

	IFileManager::Get().Delete(*Source);
	TestFalse(TEXT("Deleted source is rejected"), AuditWrite::WriteVerified(TEXT("gone"), Out, Ctx));

#if PLATFORM_WINDOWS
	// Same size, sub-second time difference: what a quick resave or sync looks
	// like, and what a seconds-resolution stat would miss.
	const int64 WholeSecond = 132000000000000000LL;
	FFileHelper::SaveStringToFile(TEXT("rev1"), *Source);
	if (TestTrue(TEXT("Set source time"), SetWriteTicks(Source, WholeSecond)))
	{
		Ctx.Stat = FAuditFileStat::Read(Source);
		FFileHelper::SaveStringToFile(TEXT("rev2"), *Source);
		TestTrue(TEXT("Set sub-second time"), SetWriteTicks(Source, WholeSecond + 5000)); // +0.5 ms
		TestFalse(TEXT("Same-size sub-second rewrite is rejected"), AuditWrite::WriteVerified(TEXT("subsecond"), Out, Ctx));

		TestTrue(TEXT("Restore source time"), SetWriteTicks(Source, WholeSecond));
		TestTrue(TEXT("Identical stat writes"), AuditWrite::WriteVerified(TEXT("identical"), Out, Ctx));
		TestEqual(TEXT("Identical-stat content in place"), ReadAll(Out), FString(TEXT("identical")));
	}
#endif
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
	TestEqual(TEXT("Has the first content"), ReadAll(Out), FString(TEXT("one")));
	TestTrue(TEXT("Replaces an existing file"), AuditWrite::WriteAtomic(TEXT("two"), Out));
	TestEqual(TEXT("Has the new content"), ReadAll(Out), FString(TEXT("two")));
	TestEqual(TEXT("No temp files left"), CountTempFiles(Dir), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditTempSweepTest, "Fathom.Audit.Write.TempSweep",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditTempSweepTest::RunTest(const FString& Parameters)
{
	// Laid out like Saved/Fathom: the manifest at the root, audits nested.
	const FString Dir = MakeTestDir();
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };
	const FString OldTmp = Dir / TEXT("Audit/v1/Sub/Asset.md.1.1.tmp");
	const FString OldManifestTmp = Dir / TEXT("audit-manifest.json.1.3.tmp");
	const FString NewTmp = Dir / TEXT("Audit/v1/Sub/Asset.md.1.2.tmp");
	const FString Unrelated = Dir / TEXT("Audit/v1/Other.tmp");
	const FDateTime Old = FDateTime::UtcNow() - FTimespan::FromMinutes(11.0);
	for (const FString& Path : { OldTmp, OldManifestTmp, NewTmp, Unrelated })
	{
		FFileHelper::SaveStringToFile(TEXT("x"), *Path);
	}
	IFileManager::Get().SetTimeStamp(*OldTmp, Old);
	IFileManager::Get().SetTimeStamp(*OldManifestTmp, Old);
	IFileManager::Get().SetTimeStamp(*Unrelated, Old);

	AuditWrite::SweepStaleTempFiles(Dir, FTimespan::FromMinutes(10.0));

	TestFalse(TEXT("Old nested audit temp file swept"), IFileManager::Get().FileExists(*OldTmp));
	TestFalse(TEXT("Old manifest temp file swept"), IFileManager::Get().FileExists(*OldManifestTmp));
	TestTrue(TEXT("Recent audit temp file kept"), IFileManager::Get().FileExists(*NewTmp));
	TestTrue(TEXT("Unrelated temp file kept"), IFileManager::Get().FileExists(*Unrelated));
	return true;
}

#if PLATFORM_WINDOWS
// Needs Windows 10 1709+ on NTFS for POSIX renames. On other file systems the
// replace falls back to MoveFileExW, which waits for readers to close.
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

	// Raw Win32: UE's own writer shares nothing by default, so it would refuse
	// any reader. A sync tool that rewrites in place shares read.
	{
		const HANDLE Writer = ::CreateFileW(*FPaths::ConvertRelativePathToFull(Held), GENERIC_WRITE, FILE_SHARE_READ,
			nullptr, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		TestTrue(TEXT("Can be rewritten in place while held"), Writer != INVALID_HANDLE_VALUE);
		if (Writer != INVALID_HANDLE_VALUE)
		{
			::CloseHandle(Writer);
		}
	}
	TestTrue(TEXT("Can be deleted while held"), IFileManager::Get().Delete(*Held));
	TestTrue(TEXT("Can be renamed over while held"), AuditWrite::WriteAtomic(TEXT("replaced"), Other));

	TArray<uint8> Bytes;
	Bytes.SetNumUninitialized(OtherReader->TotalSize());
	OtherReader->Serialize(Bytes.GetData(), Bytes.Num());
	TestTrue(TEXT("Held reader keeps the old contents"), Bytes.Num() == 5 && FMemory::Memcmp(Bytes.GetData(), "other", 5) == 0);

	HeldReader.Reset();
	OtherReader.Reset();

	TestEqual(TEXT("Replacement is in place"), ReadAll(Other), FString(TEXT("replaced")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditWriteContentionTest, "Fathom.Audit.Write.Contention",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditWriteContentionTest::RunTest(const FString& Parameters)
{
	const FString Dir = MakeTestDir();
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };
	const FString Out = Dir / TEXT("Asset.md");
	const FName Package(TEXT("/Game/Test/Asset"));

	// Two writes below give up on purpose: retries exhausted, and read-only.
	AddExpectedMessagePlain(TEXT("Failed to replace"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 2);

	auto Reset = [&Out]() { FFileHelper::SaveStringToFile(TEXT("old"), *Out); };
	auto Block = [this, &Out]()
	{
		const HANDLE Blocker = OpenBlocker(Out);
		TestTrue(TEXT("Blocker opens"), Blocker != INVALID_HANDLE_VALUE);
		return Blocker;
	};
	// Well under the ~1.05 s retry budget, so a rejection below comes from the
	// re-check after the release, not from running out of retries.
	constexpr double BeforeRetriesRunOut = 0.9;

	// A reader without share-delete closes within the retry window: the write lands.
	{
		Reset();
		TFuture<void> Release = ReleaseLater(Block(), 0.2f);
		TestTrue(TEXT("Busy then free writes"), AuditWrite::WriteAtomic(TEXT("new"), Out));
		Release.Wait();
		TestEqual(TEXT("New content after wait"), ReadAll(Out), FString(TEXT("new")));
	}

	// The same through the verified path: the re-check after waiting passes.
	{
		Reset();
		const TSharedRef<FAuditWriteState> State = MakeShared<FAuditWriteState>();
		const FAuditWriteContext Ctx = MakeContext(State, Package);
		TFuture<void> Release = ReleaseLater(Block(), 0.2f);
		TestTrue(TEXT("Verified busy then free writes"), AuditWrite::WriteVerified(TEXT("verified"), Out, Ctx));
		Release.Wait();
		TestEqual(TEXT("Verified content after wait"), ReadAll(Out), FString(TEXT("verified")));
	}

	// The reader outlasts the retries: the write fails cleanly.
	{
		Reset();
		const HANDLE Blocker = Block();
		TestFalse(TEXT("Held past the retries fails"), AuditWrite::WriteAtomic(TEXT("new"), Out));
		::CloseHandle(Blocker);
		TestEqual(TEXT("Old content kept"), ReadAll(Out), FString(TEXT("old")));
		TestEqual(TEXT("No temp file left after giving up"), CountTempFiles(Dir), 0);
	}

	// A newer dispatch arrives while this write waits: it must not land after.
	{
		Reset();
		const TSharedRef<FAuditWriteState> State = MakeShared<FAuditWriteState>();
		const FAuditWriteContext Ctx = MakeContext(State, Package);
		TFuture<void> Release = ReleaseLater(Block(), 0.2f, [State, Package]() { State->BeginGeneration(Package); });
		const double Start = FPlatformTime::Seconds();
		TestFalse(TEXT("Superseded while retrying is rejected"), AuditWrite::WriteVerified(TEXT("new"), Out, Ctx));
		const double Elapsed = FPlatformTime::Seconds() - Start;
		Release.Wait();
		TestTrue(FString::Printf(TEXT("Rejected on the re-check, not by running out (%.2fs)"), Elapsed), Elapsed < BeforeRetriesRunOut);
		TestEqual(TEXT("Old content kept when superseded"), ReadAll(Out), FString(TEXT("old")));
		TestEqual(TEXT("No temp file left when superseded"), CountTempFiles(Dir), 0);
	}

	// Shutdown while this write waits.
	{
		Reset();
		const TSharedRef<FAuditWriteState> State = MakeShared<FAuditWriteState>();
		const FAuditWriteContext Ctx = MakeContext(State, Package);
		TFuture<void> Release = ReleaseLater(Block(), 0.2f, [State]() { State->bShuttingDown = true; });
		const double Start = FPlatformTime::Seconds();
		TestFalse(TEXT("Shutdown while retrying is rejected"), AuditWrite::WriteVerified(TEXT("new"), Out, Ctx));
		const double Elapsed = FPlatformTime::Seconds() - Start;
		Release.Wait();
		TestTrue(FString::Printf(TEXT("Stopped on the re-check, not by running out (%.2fs)"), Elapsed), Elapsed < BeforeRetriesRunOut);
		TestEqual(TEXT("Old content kept on shutdown"), ReadAll(Out), FString(TEXT("old")));
		TestEqual(TEXT("No temp file left on shutdown"), CountTempFiles(Dir), 0);
	}

	// A read-only audit will never be replaceable: no point waiting.
	{
		Reset();
		FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*Out, true);
		const double Start = FPlatformTime::Seconds();
		TestFalse(TEXT("Read-only destination fails"), AuditWrite::WriteAtomic(TEXT("new"), Out));
		const double Elapsed = FPlatformTime::Seconds() - Start;
		FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*Out, false);
		TestTrue(FString::Printf(TEXT("Read-only fails without retrying (%.2fs)"), Elapsed), Elapsed < 0.5);
		TestEqual(TEXT("Old content kept when read-only"), ReadAll(Out), FString(TEXT("old")));
		TestEqual(TEXT("No temp file left when read-only"), CountTempFiles(Dir), 0);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditWriteLongPathTest, "Fathom.Audit.Write.LongPath",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditWriteLongPathTest::RunTest(const FString& Parameters)
{
	const FString Root = MakeTestDir();
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Root, false, true); };
	FString Dir = Root;
	// Windows caps directories at 248 characters without the \\?\ prefix, which
	// UE only adds past MAX_PATH, so no intermediate directory may end in that gap.
	const FString Segment = TEXT("LongPathSegment_abcdefghijklmnopqrstuvwxyz");
	while (Dir.Len() < MAX_PATH + 40)
	{
		const int32 Next = Dir.Len() + 1 + Segment.Len();
		if (Next >= MAX_PATH - 12 && Next <= MAX_PATH + 2)
		{
			Dir /= FString::ChrN(MAX_PATH + 3 - Dir.Len() - 1, TEXT('x'));
		}
		else
		{
			Dir /= Segment;
		}
	}
	if (!TestTrue(TEXT("Long directory created"), IFileManager::Get().MakeDirectory(*Dir, true)))
	{
		return false;
	}
	const FString Source = Dir / TEXT("Asset.uasset");
	const FString Out = Dir / TEXT("Asset.md");
	FFileHelper::SaveStringToFile(TEXT("rev1"), *Source);

	const TSharedRef<FAuditWriteState> State = MakeShared<FAuditWriteState>();
	FAuditWriteContext Ctx = MakeContext(State, FName(TEXT("/Game/Test/Asset")));
	Ctx.SourcePath = Source;
	Ctx.Stat = FAuditFileStat::Read(Source);
	TestTrue(TEXT("Long-path source is statted"), Ctx.Stat.IsSet());
	TestTrue(TEXT("Long-path verified write"), AuditWrite::WriteVerified(TEXT("one"), Out, Ctx));
	TestTrue(TEXT("Long-path replace"), AuditWrite::WriteAtomic(TEXT("two"), Out));
	TestEqual(TEXT("Long-path content"), ReadAll(Out), FString(TEXT("two")));
	TestEqual(TEXT("No long-path temp files"), CountTempFiles(Dir), 0);
	return true;
}
#endif

#endif // WITH_DEV_AUTOMATION_TESTS
