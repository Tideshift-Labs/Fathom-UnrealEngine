#include "Audit/AuditWrite.h"

#include "Audit/AuditFileUtils.h"
#include "FathomUELinkModule.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include "Windows/WindowsHWrapper.h"
#include "Windows/HideWindowsPlatformTypes.h"
#endif

namespace
{
	enum class EReplaceResult : uint8
	{
		Replaced,
		/** Another process has the destination open. Worth retrying shortly. */
		Busy,
		Failed,
	};

	/**
	 * Backoff between replace attempts while a reader holds the audit: about 1 s
	 * in total. Kept short because a worker sleeping here still counts against
	 * the subsystem's in-flight write cap.
	 */
	constexpr float ReplaceRetrySeconds[] = { 0.05f, 0.1f, 0.2f, 0.3f, 0.4f };
	constexpr int32 MaxReplaceAttempts = UE_ARRAY_COUNT(ReplaceRetrySeconds) + 1;

	FString MakeTempPath(const FString& OutputPath)
	{
		static std::atomic<uint32> Counter{0};
		return FString::Printf(TEXT("%s.%u.%u.tmp"), *OutputPath, FPlatformProcess::GetCurrentProcessId(), Counter.fetch_add(1));
	}

#if PLATFORM_WINDOWS
	/**
	 * What FWindowsPlatformFile does before calling Win32: an absolute path with
	 * backslashes, and the \\?\ prefix once it reaches MAX_PATH, so long paths
	 * work without the LongPathsEnabled registry setting.
	 */
	FString ToWin32Path(const FString& Path)
	{
		FString Result = FPaths::ConvertRelativePathToFull(Path);
		Result.ReplaceCharInline(TEXT('/'), TEXT('\\'));
		if (Result.Len() >= MAX_PATH && !Result.StartsWith(TEXT("\\\\?\\")))
		{
			Result = Result.StartsWith(TEXT("\\\\"))
				? TEXT("\\\\?\\UNC\\") + Result.RightChop(2)
				: TEXT("\\\\?\\") + Result;
		}
		return Result;
	}

	/** Always prefixed, which is what SetFileInformationByHandle renames want. */
	FString ToVerbatimWin32Path(const FString& Path)
	{
		FString Result = ToWin32Path(Path);
		if (!Result.StartsWith(TEXT("\\\\?\\")))
		{
			Result = Result.StartsWith(TEXT("\\\\"))
				? TEXT("\\\\?\\UNC\\") + Result.RightChop(2)
				: TEXT("\\\\?\\") + Result;
		}
		return Result;
	}

	/**
	 * Rename with POSIX semantics (Windows 10 1709+, NTFS): the destination is
	 * replaced even while a reader holds it open with share-delete, and that
	 * reader keeps the old contents. MoveFileExW refuses while any handle is
	 * open. The SDK hides these declarations behind _WIN32_WINNT, which UE sets
	 * to an older version, so they are mirrored here.
	 */
	enum class EPosixRename : uint8 { Done, Unsupported, Error };

	EPosixRename PosixRename(const FString& Tmp, const FString& Dest, DWORD& OutError)
	{
		OutError = ERROR_SUCCESS;
		constexpr int32 FileRenameInfoExClass = 22; // FILE_INFO_BY_HANDLE_CLASS::FileRenameInfoEx
		constexpr DWORD ReplaceIfExists = 0x1;      // FILE_RENAME_FLAG_REPLACE_IF_EXISTS
		constexpr DWORD PosixSemantics = 0x2;       // FILE_RENAME_FLAG_POSIX_SEMANTICS
		struct FRenameInfoEx
		{
			DWORD Flags;
			HANDLE RootDirectory;
			DWORD FileNameLength;
			WCHAR FileName[1];
		};

		// Held in locals so no temporary is freed between a call and GetLastError.
		const FString Source = ToVerbatimWin32Path(Tmp);
		const HANDLE Handle = ::CreateFileW(*Source, DELETE | SYNCHRONIZE,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (Handle == INVALID_HANDLE_VALUE)
		{
			OutError = ::GetLastError();
			return EPosixRename::Error;
		}

		const FString Target = ToVerbatimWin32Path(Dest);
		const DWORD NameBytes = Target.Len() * sizeof(WCHAR);
		TArray<uint8> Buffer;
		Buffer.SetNumZeroed(sizeof(FRenameInfoEx) + NameBytes);
		FRenameInfoEx* Info = reinterpret_cast<FRenameInfoEx*>(Buffer.GetData());
		Info->Flags = ReplaceIfExists | PosixSemantics;
		Info->RootDirectory = nullptr;
		Info->FileNameLength = NameBytes;
		FMemory::Memcpy(Info->FileName, *Target, NameBytes);

		const BOOL bOk = ::SetFileInformationByHandle(Handle, static_cast<FILE_INFO_BY_HANDLE_CLASS>(FileRenameInfoExClass), Info, Buffer.Num());
		OutError = bOk ? ERROR_SUCCESS : ::GetLastError();
		::CloseHandle(Handle);
		if (bOk)
		{
			return EPosixRename::Done;
		}
		// Older Windows, or a file system without POSIX renames (FAT, some shares).
		const bool bUnsupported = OutError == ERROR_INVALID_PARAMETER || OutError == ERROR_NOT_SUPPORTED
			|| OutError == ERROR_INVALID_FUNCTION || OutError == ERROR_INVALID_LEVEL;
		return bUnsupported ? EPosixRename::Unsupported : EPosixRename::Error;
	}
#endif

	/**
	 * Replace Dest with Tmp in one step, so a reader sees either the old file or
	 * the new one, never a missing or partial one. IFileManager::Move deletes the
	 * destination first, so it cannot be used here. (Not named ReplaceFile:
	 * winbase.h defines that as a macro.)
	 */
	EReplaceResult ReplaceAuditFile(const FString& Tmp, const FString& Dest)
	{
#if PLATFORM_WINDOWS
		DWORD Error = ERROR_SUCCESS;
		const EPosixRename Posix = PosixRename(Tmp, Dest, Error);
		if (Posix == EPosixRename::Done)
		{
			return EReplaceResult::Replaced;
		}
		if (Posix == EPosixRename::Unsupported)
		{
			// Convert first: freeing temporaries could clobber the last error.
			const FString TmpW = ToWin32Path(Tmp);
			const FString DestW = ToWin32Path(Dest);
			if (::MoveFileExW(*TmpW, *DestW, MOVEFILE_REPLACE_EXISTING))
			{
				return EReplaceResult::Replaced;
			}
			Error = ::GetLastError();
		}
		if (Error == ERROR_SHARING_VIOLATION)
		{
			return EReplaceResult::Busy;
		}
		// Access denied is also what an open handle without share-delete gives,
		// but a read-only destination, or a directory, will never succeed, so
		// do not wait on it.
		if (Error == ERROR_ACCESS_DENIED)
		{
			const DWORD Attributes = ::GetFileAttributesW(*ToWin32Path(Dest));
			const bool bNever = Attributes != INVALID_FILE_ATTRIBUTES
				&& (Attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY)) != 0;
			return bNever ? EReplaceResult::Failed : EReplaceResult::Busy;
		}
		return EReplaceResult::Failed;
#else
		// rename(2) replaces atomically on POSIX.
		return IPlatformFile::GetPlatformPhysical().MoveFile(*Dest, *Tmp) ? EReplaceResult::Replaced : EReplaceResult::Failed;
#endif
	}

	bool WriteTempFile(const FString& Content, const FString& Tmp)
	{
		if (FFileHelper::SaveStringToFile(Content, *Tmp))
		{
			return true;
		}
		IFileManager::Get().Delete(*Tmp, false, false, true);
		return false;
	}

	void DeleteTempFile(const FString& Tmp)
	{
		IFileManager::Get().Delete(*Tmp, false, false, true);
	}

	/** A superseded write is never requeued: the newer dispatch, or a deletion, owns the package. */
	void RequeueIfLatest(FAuditWriteState& State, const FAuditWriteContext& Context)
	{
		if (State.IsLatestGeneration(Context.Package, Context.Generation))
		{
			State.AddRequeue(Context.Package);
		}
	}
}

TOptional<FAuditFileStat> FAuditFileStat::Read(const FString& Path)
{
	FAuditFileStat Stat;
#if PLATFORM_WINDOWS
	WIN32_FILE_ATTRIBUTE_DATA Data;
	if (!::GetFileAttributesExW(*ToWin32Path(Path), GetFileExInfoStandard, &Data)
		|| (Data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
	{
		return {};
	}
	Stat.Size = (static_cast<int64>(Data.nFileSizeHigh) << 32) | Data.nFileSizeLow;

	// FILETIME counts 100 ns ticks from 1601-01-01, the same unit as FDateTime.
	static const int64 Epoch1601 = FDateTime(1601, 1, 1).GetTicks();
	const int64 FileTimeTicks = (static_cast<int64>(Data.ftLastWriteTime.dwHighDateTime) << 32) | Data.ftLastWriteTime.dwLowDateTime;
	Stat.ModificationTime = FDateTime(Epoch1601 + FileTimeTicks);
#else
	const FFileStatData Data = IFileManager::Get().GetStatData(*Path);
	if (!Data.bIsValid || Data.bIsDirectory)
	{
		return {};
	}
	Stat.Size = Data.FileSize;
	Stat.ModificationTime = Data.ModificationTime;
#endif
	return Stat;
}

uint32 FAuditWriteState::BeginGeneration(FName Package)
{
	FScopeLock ScopeLock(&GenerationLock);
	const uint32 Generation = ++NextGeneration;
	LatestGeneration.Add(Package, Generation);
	return Generation;
}

bool FAuditWriteState::IsLatestGeneration(FName Package, uint32 Generation)
{
	FScopeLock ScopeLock(&GenerationLock);
	const uint32* Latest = LatestGeneration.Find(Package);
	return Latest == nullptr || *Latest == Generation;
}

void FAuditWriteState::AddRequeue(FName Package)
{
	if (Package.IsNone())
	{
		return;
	}
	FScopeLock ScopeLock(&GenerationLock);
	Requeue.AddUnique(Package);
}

TArray<FName> FAuditWriteState::TakeRequeue()
{
	FScopeLock ScopeLock(&GenerationLock);
	return MoveTemp(Requeue);
}

void FAuditWriteState::AddLanded(FName Package)
{
	if (Package.IsNone())
	{
		return;
	}
	FScopeLock ScopeLock(&GenerationLock);
	Landed.AddUnique(Package);
}

TArray<FName> FAuditWriteState::TakeLanded()
{
	FScopeLock ScopeLock(&GenerationLock);
	return MoveTemp(Landed);
}

bool AuditWrite::WriteVerified(const FString& Content, const FString& OutputPath, const FAuditWriteContext& Context)
{
	FAuditWriteState& State = *Context.State;
	if (State.bShuttingDown)
	{
		return false;
	}

	// The serializer hashes the file on disk, not the bytes the gathered object
	// came from. A mismatch means the file changed in between. Content-only, so
	// it needs no lock.
	if (!Context.ExpectedHash.IsEmpty()
		&& !FAuditFileUtils::ReadStoredAuditHash(Content).Equals(Context.ExpectedHash, ESearchCase::IgnoreCase))
	{
		UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Not writing %s: source changed since it was hashed"), *OutputPath);
		RequeueIfLatest(State, Context);
		return false;
	}

	const FString Tmp = MakeTempPath(OutputPath);
	if (!WriteTempFile(Content, Tmp))
	{
		UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to write %s"), *Tmp);
		RequeueIfLatest(State, Context);
		return false;
	}

	const TCHAR* Rejection = nullptr;
	bool bSourceChanged = false;
	bool bFailed = false;
	{
		FScopeLock ScopeLock(&State.WriteLock);

		for (int32 Attempt = 1; ; ++Attempt)
		{
			if (State.bShuttingDown)
			{
				Rejection = TEXT("shutting down");
				break;
			}

			// A newer dispatch for this package supersedes us, whatever it finds.
			if (!State.IsLatestGeneration(Context.Package, Context.Generation))
			{
				Rejection = TEXT("superseded by a newer audit");
				break;
			}

			if (Context.Stat.IsSet() && FAuditFileStat::Read(Context.SourcePath) != Context.Stat)
			{
				Rejection = TEXT("source changed since it was saved");
				bSourceChanged = true;
				break;
			}

			const EReplaceResult Result = ReplaceAuditFile(Tmp, OutputPath);
			if (Result == EReplaceResult::Replaced)
			{
				break;
			}
			if (Result == EReplaceResult::Failed || Attempt >= MaxReplaceAttempts)
			{
				bFailed = true;
				break;
			}

			// A reader has the audit open. Let it finish, then re-check
			// everything: a newer generation may have been issued meanwhile.
			FScopeUnlock Unlock(&State.WriteLock);
			FPlatformProcess::Sleep(ReplaceRetrySeconds[Attempt - 1]);
		}
	}

	if (Rejection != nullptr || bFailed)
	{
		DeleteTempFile(Tmp);
		if (bFailed)
		{
			UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to replace %s"), *OutputPath);
		}
		else
		{
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Not writing %s: %s"), *OutputPath, Rejection);
		}
		if (bFailed || bSourceChanged)
		{
			RequeueIfLatest(State, Context);
		}
		return false;
	}

	State.AddLanded(Context.Package);
	UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Audit saved to %s"), *OutputPath);
	return true;
}

bool AuditWrite::WriteAtomic(const FString& Content, const FString& OutputPath)
{
	const FString Tmp = MakeTempPath(OutputPath);
	if (!WriteTempFile(Content, Tmp))
	{
		UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to write %s"), *Tmp);
		return false;
	}

	for (int32 Attempt = 1; ; ++Attempt)
	{
		const EReplaceResult Result = ReplaceAuditFile(Tmp, OutputPath);
		if (Result == EReplaceResult::Replaced)
		{
			return true;
		}
		if (Result == EReplaceResult::Failed || Attempt >= MaxReplaceAttempts)
		{
			DeleteTempFile(Tmp);
			UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to replace %s"), *OutputPath);
			return false;
		}
		FPlatformProcess::Sleep(ReplaceRetrySeconds[Attempt - 1]);
	}
}

void AuditWrite::SweepStaleTempFiles(const FString& Dir, FTimespan MaxAge)
{
	TArray<FString> TempFiles;
	IFileManager::Get().FindFilesRecursive(TempFiles, *Dir, TEXT("*.tmp"), true, false);

	const FDateTime Cutoff = FDateTime::UtcNow() - MaxAge;
	int32 Deleted = 0;
	for (const FString& Path : TempFiles)
	{
		// Only our own pattern: <name>.<md|json|txt>.<pid>.<n>.tmp.
		const FString Name = FPaths::GetCleanFilename(Path);
		if (!Name.Contains(TEXT(".md.")) && !Name.Contains(TEXT(".json.")) && !Name.Contains(TEXT(".txt.")))
		{
			continue;
		}

		const FDateTime Modified = IFileManager::Get().GetTimeStamp(*Path);
		if (Modified != FDateTime::MinValue() && Modified < Cutoff && IFileManager::Get().Delete(*Path, false, false, true))
		{
			++Deleted;
		}
	}

	if (Deleted > 0)
	{
		UE_LOG(LogFathomUELink, Log, TEXT("Fathom: Removed %d leftover temporary audit file(s)"), Deleted);
	}
}
