#include "Audit/ReauditGate.h"

#include "BlueprintAuditSubsystem.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Audit/AuditLoadGuard.h"
#include "HAL/FileManager.h"
#include "Misc/PackageName.h"
#include "UObject/LinkerLoad.h"
#include "UObject/Package.h"

namespace
{
	FReauditGateResult MakeRetry(FReauditGateResult&& Result, FString Reason)
	{
		Result.Outcome = EReauditGateOutcome::Retry;
		Result.RetryReason = MoveTemp(Reason);
		return MoveTemp(Result);
	}

	FReauditGateResult MakeDeferred(FReauditGateResult&& Result, EReauditDeferReason Reason, FName Blocking)
	{
		Result.Outcome = EReauditGateOutcome::Deferred;
		Result.Deferral.Reason = Reason;
		Result.Deferral.BlockingPackage = Blocking;
		return MoveTemp(Result);
	}

	EReauditDeferReason ToDeferReason(AuditIdentity::EVerdict Verdict)
	{
		return Verdict == AuditIdentity::EVerdict::Changed ? EReauditDeferReason::Changed : EReauditDeferReason::Unverifiable;
	}

	bool IsScriptPackage(FName Package)
	{
		const FNameBuilder Name(Package);
		return FPackageName::IsScriptPackage(Name.ToView());
	}
}

const TArray<FName>& FReauditWalkCache::GetRegistryHardDependencies(const IAssetRegistry& Registry, FName Package)
{
	if (const TArray<FName>* Cached = RegistryHardDependencies.Find(Package))
	{
		return *Cached;
	}
	++NumRegistryQueries;
	TArray<FName> Dependencies;
	Registry.GetDependencies(Package, Dependencies, UE::AssetRegistry::EDependencyCategory::Package,
		UE::AssetRegistry::FDependencyQuery(UE::AssetRegistry::EDependencyQuery::Hard));
	return RegistryHardDependencies.Add(Package, MoveTemp(Dependencies));
}

const TArray<FName>& FReauditWalkCache::GetRegistryClosure(const IAssetRegistry& Registry, FName Package)
{
	if (const TArray<FName>* Cached = RegistryClosures.Find(Package))
	{
		return *Cached;
	}
	TArray<FName> Closure;
	TArray<FName> Pending = GetRegistryHardDependencies(Registry, Package);
	TSet<FName> Visited;
	Visited.Add(Package);
	for (int32 Cursor = 0; Cursor < Pending.Num(); ++Cursor)
	{
		const FName Dependency = Pending[Cursor];
		bool bAlreadyVisited = false;
		Visited.Add(Dependency, &bAlreadyVisited);
		if (bAlreadyVisited || Dependency.IsNone() || IsScriptPackage(Dependency))
		{
			continue;
		}
		Closure.Add(Dependency);
		Pending.Append(GetRegistryHardDependencies(Registry, Dependency));
	}
	return RegistryClosures.Add(Package, MoveTemp(Closure));
}

bool FReauditWalkCache::GetSummary(FName Package, const FString& Path, const FAuditFileStat& CurrentStat, FAuditPackageSummary& OutSummary)
{
	if (const FCachedSummary* Cached = Summaries.Find(Package); Cached != nullptr && Cached->Stat == CurrentStat)
	{
		OutSummary = Cached->Summary;
		return true;
	}

	// ReadSummaryFromFile returns no stat, so the stat on each side is what
	// ties the summary to CurrentStat.
	++NumSummaryReads;
	const TOptional<FAuditFileStat> Before = FAuditFileStat::Read(Path);
	if (!Before.IsSet() || *Before != CurrentStat)
	{
		return false;
	}
	const FAuditPackageSummary Summary = AuditPackageRead::ReadSummaryFromFile(Path);
	const TOptional<FAuditFileStat> After = FAuditFileStat::Read(Path);
	if (!After.IsSet() || *After != *Before || !Summary.bValid)
	{
		return false;
	}

	Summaries.Add(Package, FCachedSummary{ CurrentStat, Summary });
	OutSummary = Summary;
	return true;
}

void FReauditWalkCache::InvalidateRegistry()
{
	RegistryHardDependencies.Reset();
	RegistryClosures.Reset();
}

void FReauditWalkCache::Reset()
{
	InvalidateRegistry();
	Summaries.Reset();
	NumSummaryReads = 0;
	NumRegistryQueries = 0;
}

TArray<FName> ReauditGate::BuildClosure(FName EntryPackage, const FDiskPackageInfo& Disk, const IAssetRegistry& Registry, FReauditWalkCache& Cache)
{
	// The disk list includes soft and editor-only references. Where the
	// registry knows the edge, it says whether it is hard; a new edge it does
	// not know yet is taken as hard.
	TArray<FName> RegistryAll;
	Registry.GetDependencies(EntryPackage, RegistryAll, UE::AssetRegistry::EDependencyCategory::Package);
	const TArray<FName>& RegistryHard = Cache.GetRegistryHardDependencies(Registry, EntryPackage);
	const TSet<FName> KnownEdges(RegistryAll);
	const TSet<FName> HardEdges(RegistryHard);

	TArray<FName> Pending;
	for (const FName Dependency : Disk.Dependencies)
	{
		if (!KnownEdges.Contains(Dependency) || HardEdges.Contains(Dependency))
		{
			Pending.Add(Dependency);
		}
	}
	// A renamed package's disk list lost the entries that named siblings
	// under their old paths. The registry has them under the new ones.
	if (Disk.bRenamed)
	{
		Pending.Append(RegistryHard);
	}

	TArray<FName> Closure;
	TSet<FName> Visited;
	Visited.Add(EntryPackage);
	const auto Visit = [&Closure, &Visited](FName Package)
	{
		bool bAlreadyVisited = false;
		Visited.Add(Package, &bAlreadyVisited);
		if (!bAlreadyVisited && !Package.IsNone() && !IsScriptPackage(Package))
		{
			Closure.Add(Package);
			return true;
		}
		return false;
	};
	for (const FName Direct : Pending)
	{
		if (Visit(Direct))
		{
			// A closed set, so a later direct dependency inside it adds nothing.
			for (const FName Package : Cache.GetRegistryClosure(Registry, Direct))
			{
				Visit(Package);
			}
		}
	}
	return Closure;
}

FReauditGateResult ReauditGate::CheckBeforeLoad(const FStaleCheckEntry& Entry, const FReauditGateInputs& Inputs)
{
	FReauditGateResult Result;
	const FName EntryPackage(*Entry.PackageName);
	FExternalChangeState& State = Inputs.State;

	// 1. Phase 2's read: it must have succeeded with package data, and the
	// file must still be the one it read.
	if (!Entry.Stat.IsSet() || !Entry.Disk.IsValid() || !Entry.Disk->bHasPackageData)
	{
		return MakeRetry(MoveTemp(Result), TEXT("its file could not be read in one piece"));
	}
	if (!Entry.Disk->Summary.bValid)
	{
		return MakeRetry(MoveTemp(Result), TEXT("its package summary is invalid"));
	}
	if (FAuditFileStat::Read(Entry.SourcePath) != Entry.Stat)
	{
		return MakeRetry(MoveTemp(Result), TEXT("its file changed since it was read"));
	}

	// 2-3. A resident entry is audited from memory only if memory provably
	// came from this file. Loading would return the resident object. The
	// package's primary asset counts too: if the file's asset has another
	// name, the gather would still select the resident one.
	UPackage* const EntryPkg = FindPackage(nullptr, *Entry.PackageName);
	const bool bEntryResident = IsValid(EntryPkg)
		&& (Entry.Asset.IsAssetLoaded() || FLinkerLoad::FindExistingLinkerForPackage(EntryPkg) != nullptr
			|| IsValid(EntryPkg->FindAssetInPackage()));
	if (bEntryResident)
	{
		const FIdentityFacts Facts = State.MakeFacts(EntryPkg, Entry.SourcePath, Entry.Stat, &Entry.Disk->Summary, Inputs.bOpenLoaderLocksFile);
		const AuditIdentity::EVerdict Verdict = AuditIdentity::Evaluate(Facts, /*bDependency*/ false);
		if (Verdict != AuditIdentity::EVerdict::Verified)
		{
			return MakeDeferred(MoveTemp(Result), ToDeferReason(Verdict), EntryPackage);
		}
		FReauditVerifiedResident& Verified = Result.Verified.AddDefaulted_GetRef();
		Verified.Package = EntryPackage;
		Verified.Pkg = EntryPkg;
		Verified.bPostInit = Facts.bPostInitWitness;
		Verified.Stat = Entry.Stat;
		Verified.Path = Entry.SourcePath;
	}

	// 4. The walk. The load guard first, over everything the load would pull
	// in: a new hard reference to an unloadable package is caught here,
	// where the guard's own checks cover only the package itself.
	Result.Closure = BuildClosure(EntryPackage, *Entry.Disk, Inputs.Registry, Inputs.Cache);
	if (Inputs.IsUnloadable || FAuditLoadGuard::HasUnloadablePackages())
	{
		const auto IsUnloadable = [&Inputs](FName Package)
		{
			return Inputs.IsUnloadable ? Inputs.IsUnloadable(Package) : FAuditLoadGuard::IsUnloadable(Package.ToString());
		};
		for (const FName Package : Result.Closure)
		{
			if (IsUnloadable(Package))
			{
				Result.Outcome = EReauditGateOutcome::SkippedLoadGuard;
				Result.SkippedPackage = Package;
				return Result;
			}
		}
	}

	// Every resident closure package in the witness class set: the gather and
	// PostLoad read them (parent classes, row structs, material parents,
	// blackboards, parent graphs), wherever they live.
	for (const FName Package : Result.Closure)
	{
		// FindWitnessAsset treats a garbage package or asset as not resident.
		UPackage* const DepPkg = FindPackage(nullptr, *Package.ToString());
		if (State.FindWitnessAsset(DepPkg) == nullptr)
		{
			continue;
		}
		if (DepPkg->IsDirty())
		{
			return MakeDeferred(MoveTemp(Result), EReauditDeferReason::DependencyDirty, Package);
		}

		const FString Path = AuditIdentity::GetPackageFilePath(DepPkg);
		if (Path.IsEmpty())
		{
			// No file to compare with, now or on a later try.
			return MakeDeferred(MoveTemp(Result), EReauditDeferReason::Unverifiable, Package);
		}
		const TOptional<FAuditFileStat> Stat = FAuditFileStat::Read(Path);
		FIdentityFacts Facts = State.MakeFacts(DepPkg, Path, Stat, nullptr, Inputs.bOpenLoaderLocksFile);
		AuditIdentity::EVerdict Verdict = AuditIdentity::Evaluate(Facts, /*bDependency*/ true);

		FAuditPackageSummary Summary;
		if (Verdict == AuditIdentity::EVerdict::NeedsSummary)
		{
			if (!Stat.IsSet())
			{
				// Gone from disk while memory still has it: that is a change.
				if (!IFileManager::Get().FileExists(*Path))
				{
					return MakeDeferred(MoveTemp(Result), EReauditDeferReason::Changed, Package);
				}
				return MakeRetry(MoveTemp(Result), FString::Printf(TEXT("dependency %s could not be statted"), *Package.ToString()));
			}
			if (!Inputs.Cache.GetSummary(Package, Path, *Stat, Summary))
			{
				return MakeRetry(MoveTemp(Result), FString::Printf(TEXT("dependency %s could not be read"), *Package.ToString()));
			}
			Facts.DiskSummary = &Summary;
			Verdict = AuditIdentity::Evaluate(Facts, /*bDependency*/ true);
		}
		if (Verdict != AuditIdentity::EVerdict::Verified)
		{
			return MakeDeferred(MoveTemp(Result), ToDeferReason(Verdict), Package);
		}

		FReauditVerifiedResident& Verified = Result.Verified.AddDefaulted_GetRef();
		Verified.Package = Package;
		Verified.Pkg = DepPkg;
		Verified.bPostInit = Facts.bPostInitWitness;
		Verified.Stat = Stat;
		Verified.Path = Path;
	}

	return Result;
}

bool ReauditGate::RevalidateAfterLoad(const FReauditGateResult& Before, const FLoadCapture& Capture,
	const FExternalChangeState& State, FString& OutReason)
{
	// A resident package the load relinked: its exports stayed, its file may
	// not be theirs, and the load resolved imports through it.
	for (const FName Relinked : Capture.RelinkedResidents)
	{
		OutReason = FString::Printf(TEXT("%s was relinked during the load"), *Relinked.ToString());
		return false;
	}

	// End-loads fire inside the load's flush, so anything the load relinked or
	// replaced is already recorded.
	for (const FReauditVerifiedResident& Verified : Before.Verified)
	{
		const UPackage* const Now = FindPackage(nullptr, *Verified.Package.ToString());
		if (Now == nullptr || Now != Verified.Pkg.Get())
		{
			OutReason = FString::Printf(TEXT("%s was replaced during the load"), *Verified.Package.ToString());
			return false;
		}
		const FWitnessLookup Lookup = State.FindRecord(Now);
		if (Lookup.Record == nullptr || Lookup.Record->bRelinked || Lookup.bPostInit != Verified.bPostInit)
		{
			OutReason = FString::Printf(TEXT("%s was relinked during the load"), *Verified.Package.ToString());
			return false;
		}
		if (Verified.Stat.IsSet() && FAuditFileStat::Read(Verified.Path) != Verified.Stat)
		{
			OutReason = FString::Printf(TEXT("%s changed on disk during the load"), *Verified.Package.ToString());
			return false;
		}
	}
	return true;
}
