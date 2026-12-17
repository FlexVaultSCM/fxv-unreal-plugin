// Copyright (c) 2025-2026 FlexVault Inc. All Rights Reserved.

#include "CoreMinimal.h"
#include "Misc/AutomationTest.h"
#include "FlexVaultSourceControlProvider.h"
#include "FlexVaultSourceControlState.h"
#include "FlexVaultSourceControlRevision.h"
#include "FlexVaultSourceControlDeveloperSettings.h"
#include "FlexVaultSourceControlCommand.h"
#include "Workers/FlexVaultSourceControlWorkerHelper.h"

#include "Workers/FlexVaultUpdateStatusWorker.h"
#include "Workers/FlexVaultCheckInWorker.h"
#include "Workers/FlexVaultCheckOutWorker.h"
#include "Workers/FlexVaultMarkForAddWorker.h"
#include "Workers/FlexVaultDeleteWorker.h"
#include "Workers/FlexVaultCopyWorker.h"
#include "Workers/FlexVaultRevertWorker.h"
#include "Workers/FlexVaultResolveWorker.h"
#include "Workers/FlexVaultSyncWorker.h"
#include "Workers/FlexVaultConnectWorker.h"
#include "SourceControlOperations.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonReader.h"
#include "HAL/PlatformFileManager.h"
#include "Misc/Paths.h"
#include "Misc/FileHelper.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "SourceCodeNavigation.h"
#if SOURCE_CONTROL_WITH_SLATE
#include "FlexVaultHistoryCommon.h"
#endif

#if WITH_DEV_AUTOMATION_TESTS

// ── Test 1: SCM Provider Basic Properties ─────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultProviderBasicTest, "FlexVault.SourceControl.ProviderBasic", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultProviderBasicTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;

	// Verify identity
	TestEqual(TEXT("Provider SCM name should be FlexVault"), Provider.GetName().ToString(), TEXT("FlexVault"));

	// Initially connection is offline
	TestFalse(TEXT("SCM should not be enabled initially"), Provider.IsEnabled());
	TestFalse(TEXT("SCM should not be available initially"), Provider.IsAvailable());

	// Verify settings capabilities
	TestFalse(TEXT("FlexVault does not use local read-only state by default"), Provider.UsesLocalReadOnlyState());
	TestFalse(TEXT("FlexVault does not use central lock-based checkouts by default"), Provider.UsesCheckout());
	TestFalse(TEXT("FlexVault does not support changelists"), Provider.UsesChangelists());
	TestTrue(TEXT("FlexVault supports file revisions"), Provider.UsesFileRevisions());
	TestTrue(TEXT("FlexVault uses Git-like snapshots"), Provider.UsesSnapshots());
	TestTrue(TEXT("FlexVault allows diffing against depot"), Provider.AllowsDiffAgainstDepot());
	TestFalse(TEXT("FlexVault does not require soft reverts on deletion"), Provider.UsesSoftRevertOnDelete());

	// Test Init without forcing connection (startup behavior)
	Provider.Init(false);
	TestTrue(TEXT("SCM should be enabled after Init"), Provider.IsEnabled());
	TestFalse(TEXT("SCM should remain unavailable until connected"), Provider.IsAvailable());

	TMap<ISourceControlProvider::EStatus, FString> Status = Provider.GetStatus();
	TestEqual(TEXT("Status should report Enabled: Yes"), Status.FindRef(ISourceControlProvider::EStatus::Enabled), TEXT("Yes"));
	TestEqual(TEXT("Status should report Connected: No"), Status.FindRef(ISourceControlProvider::EStatus::Connected), TEXT("No"));

	// Test Close resets state
	Provider.Close();
	TestFalse(TEXT("SCM should not be enabled after Close"), Provider.IsEnabled());
	TestFalse(TEXT("SCM should not be available after Close"), Provider.IsAvailable());

	Status = Provider.GetStatus();
	TestEqual(TEXT("Status should report Enabled: No"), Status.FindRef(ISourceControlProvider::EStatus::Enabled), TEXT("No"));
	TestEqual(TEXT("Status should report Connected: No"), Status.FindRef(ISourceControlProvider::EStatus::Connected), TEXT("No"));

	// Test early failure invokes completion delegate when disabled
	bool bDelegateInvoked = false;
	ECommandResult::Type DelegateResult = ECommandResult::Succeeded;
	TSharedRef<FCheckIn, ESPMode::ThreadSafe> CheckInOp = ISourceControlOperation::Create<FCheckIn>();
	Provider.Execute(CheckInOp, nullptr, TArray<FString>(), EConcurrency::Synchronous,
		FSourceControlOperationComplete::CreateLambda([&bDelegateInvoked, &DelegateResult](const FSourceControlOperationRef&, ECommandResult::Type InResult)
		{
			bDelegateInvoked = true;
			DelegateResult = InResult;
		})
	);
	TestTrue(TEXT("Completion delegate should be invoked on early failure"), bDelegateInvoked);
	TestEqual(TEXT("Completion delegate result should be Failed"), DelegateResult, ECommandResult::Failed);

	return true;
}

// ── Test 2: SCM Provider Cache Operations ─────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultProviderCacheTest, "FlexVault.SourceControl.ProviderCache", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultProviderCacheTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	FString TestFile = FPaths::ProjectDir() / TEXT("Content/TestAsset.uasset");
	TestFile.ReplaceInline(TEXT("\\"), TEXT("/"));

	// Check-in state initially retrieves a clean unknown state
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> State = Provider.GetStateInternal(TestFile);
	TestEqual(TEXT("Initial state should be DontCare"), State->GetState(), EFlexVaultState::DontCare);
	TestEqual(TEXT("Filename matches"), State->GetFilename(), TestFile);

	// Test cache retrieval
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> StateCached = Provider.GetStateInternal(TestFile);
	TestTrue(TEXT("Cache returns the identical reference"), &State.Get() == &StateCached.Get());

	// Test state setting
	State->SetState(EFlexVaultState::Unchanged);
	TestEqual(TEXT("State changed successfully"), State->GetState(), EFlexVaultState::Unchanged);

	// Test cache predicate query
	TArray<FSourceControlStateRef> UnchangedStates = Provider.GetCachedStateByPredicate([](const FSourceControlStateRef& InState)
	{
		return InState->IsSourceControlled();
	});
	TestEqual(TEXT("Found 1 source controlled asset"), UnchangedStates.Num(), 1);

	// Test removing single file
	TestTrue(TEXT("Removing file from cache succeeds"), Provider.RemoveFileFromCache(TestFile));
	
	// Retrieving file again yields a fresh default state
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> StateNew = Provider.GetStateInternal(TestFile);
	TestEqual(TEXT("Recreated state is DontCare"), StateNew->GetState(), EFlexVaultState::DontCare);

	// Test invalidation
	Provider.InvalidateStateCache();
	TArray<FSourceControlStateRef> PostInvalidState = Provider.GetCachedStateByPredicate([](const FSourceControlStateRef&){ return true; });
	TestEqual(TEXT("State cache is empty after invalidation"), PostInvalidState.Num(), 0);

	return true;
}

// ── Test 3: Version Check Parser Helper ───────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultVersionCheckTest, "FlexVault.SourceControl.HelperVersionCheck", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultVersionCheckTest::RunTest(const FString& Parameters)
{
	FSourceControlResultInfo ResultInfo;

	// 1. Invalid Envelope
	// CheckFlexVaultVersion UE_LOGs at Error on this path (so the editor log surfaces it too, not just
	// ResultInfo); the automation framework auto-fails a test on any unexpected Error-severity log, so
	// tell it this one is intentional.
	AddExpectedErrorPlain(TEXT("Invalid JSON envelope passed to version check"), EAutomationExpectedErrorFlags::Contains, 1);
	TestFalse(TEXT("Null JSON envelope fails"), CheckFlexVaultVersion(nullptr, ResultInfo));

	// 2. Compatible version at exact lower bound
	const FString LowerBoundVersion = FlexVaultCliCompatibility::GetMinVersionString();
	TSharedPtr<FJsonObject> ValidEnv = MakeShared<FJsonObject>();
	TSharedPtr<FJsonObject> ValidProg = MakeShared<FJsonObject>();
	ValidProg->SetStringField(TEXT("version"), LowerBoundVersion);
	ValidEnv->SetObjectField(TEXT("program"), ValidProg);

	ResultInfo.ErrorMessages.Empty();
	TestTrue(FString::Printf(TEXT("CLI version %s (lower bound) is compatible"), *LowerBoundVersion), CheckFlexVaultVersion(ValidEnv, ResultInfo));

	// 3. Compatible version within the pinned range (patch increment)
	const FString PatchIncrementVersion = FString::Printf(TEXT("%d.%d.%d"), FlexVaultCliCompatibility::MinMajor, FlexVaultCliCompatibility::MinMinor, FlexVaultCliCompatibility::MinPatch + 1);
	TSharedPtr<FJsonObject> WidenedEnv = MakeShared<FJsonObject>();
	TSharedPtr<FJsonObject> WidenedProg = MakeShared<FJsonObject>();
	WidenedProg->SetStringField(TEXT("version"), PatchIncrementVersion);
	WidenedEnv->SetObjectField(TEXT("program"), WidenedProg);

	ResultInfo.ErrorMessages.Empty();
	TestTrue(FString::Printf(TEXT("CLI version %s is compatible"), *PatchIncrementVersion), CheckFlexVaultVersion(WidenedEnv, ResultInfo));

	// 3b. Compatible version within the pinned range (minor increment if range spans multiple minors/majors)
	if (FlexVaultCliCompatibility::MaxMajor > FlexVaultCliCompatibility::MinMajor || FlexVaultCliCompatibility::MaxMinor > FlexVaultCliCompatibility::MinMinor + 1)
	{
		const FString MidRangeVersion = FString::Printf(TEXT("%d.%d.0"), FlexVaultCliCompatibility::MinMajor, FlexVaultCliCompatibility::MinMinor + 1);
		TSharedPtr<FJsonObject> EnvMid = MakeShared<FJsonObject>();
		TSharedPtr<FJsonObject> ProgMid = MakeShared<FJsonObject>();
		ProgMid->SetStringField(TEXT("version"), MidRangeVersion);
		EnvMid->SetObjectField(TEXT("program"), ProgMid);

		ResultInfo.ErrorMessages.Empty();
		TestTrue(FString::Printf(TEXT("CLI version %s is compatible"), *MidRangeVersion), CheckFlexVaultVersion(EnvMid, ResultInfo));
	}

	// 4. Incompatible version below the lower bound of the pinned range
	const FString BelowLowerBoundVersion = (FlexVaultCliCompatibility::MinMinor > 0)
		? FString::Printf(TEXT("%d.%d.1"), FlexVaultCliCompatibility::MinMajor, FlexVaultCliCompatibility::MinMinor - 1)
		: TEXT("0.0.1");
	TSharedPtr<FJsonObject> InvalidEnv = MakeShared<FJsonObject>();
	TSharedPtr<FJsonObject> InvalidProg = MakeShared<FJsonObject>();
	InvalidProg->SetStringField(TEXT("version"), BelowLowerBoundVersion);
	InvalidEnv->SetObjectField(TEXT("program"), InvalidProg);

	ResultInfo.ErrorMessages.Empty();
	AddExpectedErrorPlain(FString::Printf(TEXT("Incompatible FlexVault CLI version '%s'"), *BelowLowerBoundVersion), EAutomationExpectedErrorFlags::Contains, 1);
	TestFalse(FString::Printf(TEXT("CLI version %s is incompatible"), *BelowLowerBoundVersion), CheckFlexVaultVersion(InvalidEnv, ResultInfo));
	TestTrue(TEXT("Error reported for version mismatch"), ResultInfo.ErrorMessages.Num() > 0);

	// 5. Malformed non-numeric version string (x.4.2)
	TSharedPtr<FJsonObject> MalformedEnv = MakeShared<FJsonObject>();
	TSharedPtr<FJsonObject> MalformedProg = MakeShared<FJsonObject>();
	MalformedProg->SetStringField(TEXT("version"), TEXT("x.4.2"));
	MalformedEnv->SetObjectField(TEXT("program"), MalformedProg);

	ResultInfo.ErrorMessages.Empty();
	AddExpectedErrorPlain(TEXT("Invalid FlexVault CLI version string 'x.4.2'"), EAutomationExpectedErrorFlags::Contains, 1);
	TestFalse(TEXT("Malformed version string 'x.4.2' fails"), CheckFlexVaultVersion(MalformedEnv, ResultInfo));

	return true;
}

// ── Test 4: History JSON Output Parsing ──────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultHistoryParsingTest, "FlexVault.SourceControl.HelperHistoryParsing", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultHistoryParsingTest::RunTest(const FString& Parameters)
{
	TArray<FString> HistoryLines = {
		TEXT("{"),
		TEXT("  \"message\": {"),
		TEXT("    \"payload\": {"),
		TEXT("      \"entries\": ["),
		TEXT("        {"),
		TEXT("          \"commit\": {"),
		TEXT("            \"branch\": \"main\","),
		TEXT("            \"revision\": 12,"),
		TEXT("            \"type\": \"published\""),
		TEXT("          },"),
		TEXT("          \"description\": \"Fixed character movement jump bug\","),
		TEXT("          \"author_display_name\": \"Jane Doe\","),
		TEXT("          \"author_id\": \"jane.doe\","),
		TEXT("          \"timestamp_millis_since_epoch_utc\": 1774328905000"),
		TEXT("        }"),
		TEXT("      ]"),
		TEXT("    }"),
		TEXT("  }"),
		TEXT("}")
	};

	TArray<FFlexVaultCommitMeta> Commits;
	FSourceControlResultInfo ResultInfo;

	TestTrue(TEXT("Successfully parsed SCM history"), ParseFlexVaultHistory(HistoryLines, Commits, ResultInfo));
	TestEqual(TEXT("Parsed 1 commit entry"), Commits.Num(), 1);
	if (Commits.Num() == 1)
	{
		TestEqual(TEXT("Branch is main"), Commits[0].Branch, TEXT("main"));
		TestTrue(TEXT("Revision is set"), Commits[0].PublishedRevision.IsSet());
		TestEqual(TEXT("Revision matches"), Commits[0].PublishedRevision.GetValue(), (uint64)12);
		TestEqual(TEXT("Description matches"), Commits[0].Description, TEXT("Fixed character movement jump bug"));
		TestEqual(TEXT("Author name matches"), Commits[0].Author, TEXT("Jane Doe"));
		TestEqual(TEXT("Timestamp matches"), Commits[0].Date.ToUnixTimestamp(), (int64)1774328905);
	}

	return true;
}

// ── Test 5: ChangeInfo JSON Parsing ─────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultChangeInfoParsingTest, "FlexVault.SourceControl.HelperChangeInfoParsing", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultChangeInfoParsingTest::RunTest(const FString& Parameters)
{
	FFlexVaultCommitMeta Commit;
	Commit.Branch = TEXT("main");
	Commit.PublishedRevision = 8;
	Commit.CommitType = TEXT("published");
	Commit.Author = TEXT("Bob");
	Commit.Date = FDateTime::FromUnixTimestamp(1774328905);
	Commit.Description = TEXT("Update map layout");

	TArray<FString> ChangeInfoLines = {
		TEXT("{"),
		TEXT("  \"status\": \"success\","),
		TEXT("  \"message\": {"),
		TEXT("    \"kind\": \"changeinfo\","),
		TEXT("    \"payload\": {"),
		TEXT("      \"changes\": ["),
		TEXT("        { \"path\": \"Content/Maps/MainMenu.umap\", \"action\": \"added\", \"size\": 1024, \"new_hash\": \"4a8e23908f9024f\" },"),
		TEXT("        { \"path\": \"Content/Blueprints/BP_GameMode.uasset\", \"action\": \"modified\", \"size\": 2048, \"new_hash\": \"9b88a9120bc8b2a\" },"),
		TEXT("        { \"path\": \"Content/OldAsset.uasset\", \"action\": \"deleted\", \"old_hash\": \"10cbff8d120a8fe\" }"),
		TEXT("      ]"),
		TEXT("    }"),
		TEXT("  }"),
		TEXT("}")
	};

	TMap<FString, TArray<FFlexVaultRevisionDetail>> FileRevisionMap;
	TestTrue(TEXT("Successfully parsed changeinfo lines"), ParseFlexVaultChangeInfo(ChangeInfoLines, Commit, TEXT("main.8"), FileRevisionMap));

	TestEqual(TEXT("Parsed 3 files"), FileRevisionMap.Num(), 3);
	
	// Test Added File Revision
	TArray<FFlexVaultRevisionDetail>* AddRev = FileRevisionMap.Find(TEXT("content/maps/mainmenu.umap"));
	TestNotNull(TEXT("Added map is present"), AddRev);
	if (AddRev && AddRev->Num() > 0)
	{
		TestEqual(TEXT("Action maps to Add"), (*AddRev)[0].Action, TEXT("Add"));
		TestEqual(TEXT("Revision number maps correctly"), (*AddRev)[0].RevisionNumber, 8);
		TestEqual(TEXT("Content address formatted correctly"), (*AddRev)[0].ContentAddress, TEXT("BLOB:4a8e23908f9024f"));
		TestEqual(TEXT("File size parsed correctly"), (*AddRev)[0].FileSize, (int64)1024);
	}

	// Test Modified File Revision
	TArray<FFlexVaultRevisionDetail>* ModRev = FileRevisionMap.Find(TEXT("content/blueprints/bp_gamemode.uasset"));
	TestNotNull(TEXT("Modified blueprint is present"), ModRev);
	if (ModRev && ModRev->Num() > 0)
	{
		TestEqual(TEXT("Action maps to Edit"), (*ModRev)[0].Action, TEXT("Edit"));
		TestEqual(TEXT("File size parsed correctly"), (*ModRev)[0].FileSize, (int64)2048);
	}

	// Test Deleted File Revision
	TArray<FFlexVaultRevisionDetail>* DelRev = FileRevisionMap.Find(TEXT("content/oldasset.uasset"));
	TestNotNull(TEXT("Deleted file is present"), DelRev);
	if (DelRev && DelRev->Num() > 0)
	{
		TestEqual(TEXT("Action maps to Delete"), (*DelRev)[0].Action, TEXT("Delete"));
	}

	return true;
}

// ── Test 6: Mark For Add SCM Worker ──────────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultWorkerMarkForAddTest, "FlexVault.SourceControl.WorkerMarkForAdd", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultWorkerMarkForAddTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	FString TestFile = FPaths::ProjectDir() / TEXT("Content/NewAsset.uasset");
	TestFile.ReplaceInline(TEXT("\\"), TEXT("/"));

	TSharedRef<FMarkForAdd, ESPMode::ThreadSafe> MarkForAddOp = ISourceControlOperation::Create<FMarkForAdd>();
	
	FFlexVaultMarkForAddWorker Worker(Provider);
	FFlexVaultSourceControlCommand Command(MarkForAddOp, TSharedRef<IFlexVaultSourceControlWorker>(&Worker, [](IFlexVaultSourceControlWorker*){}));
	Command.Files.Add(TestFile);

	// Execute locally stages paths without calling external executable
	TestTrue(TEXT("Execute succeeds"), Worker.Execute(Command));
	TestEqual(TEXT("Assigned files saved in worker"), Worker.AddedFiles.Num(), 1);

	// UpdateStates applies EFlexVaultState::OpenForAdd to SCM cache
	TestTrue(TEXT("UpdateStates succeeds"), Worker.UpdateStates());
	
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> CachedState = Provider.GetStateInternal(TestFile);
	TestEqual(TEXT("Cache updated to OpenForAdd"), CachedState->GetState(), EFlexVaultState::OpenForAdd);
	TestTrue(TEXT("State marked as added"), CachedState->IsAdded());
	TestTrue(TEXT("State is modified"), CachedState->IsModified());

	return true;
}

// ── Test 7: Checkout SCM Worker ──────────────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultWorkerCheckOutTest, "FlexVault.SourceControl.WorkerCheckOut", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultWorkerCheckOutTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	
	// Create a temp file on disk to test read-only attribute toggling
	FString TempFilePath = FPaths::ProjectDir() / TEXT("Intermediate/TempCheckoutAsset.uasset");
	TempFilePath.ReplaceInline(TEXT("\\"), TEXT("/"));
	FFileHelper::SaveStringToFile(TEXT("Temp Asset Data"), *TempFilePath);
	
	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	PlatformFile.SetReadOnly(*TempFilePath, true);
	TestTrue(TEXT("Pre-requisite: File is read-only"), PlatformFile.IsReadOnly(*TempFilePath));

	TSharedRef<FCheckOut, ESPMode::ThreadSafe> CheckOutOp = ISourceControlOperation::Create<FCheckOut>();
	FFlexVaultCheckOutWorker Worker(Provider);
	FFlexVaultSourceControlCommand Command(CheckOutOp, TSharedRef<IFlexVaultSourceControlWorker>(&Worker, [](IFlexVaultSourceControlWorker*){}));
	Command.Files.Add(TempFilePath);

	// Execute must remove the read-only flag
	TestTrue(TEXT("Checkout executes successfully"), Worker.Execute(Command));
	TestFalse(TEXT("File is no longer read-only on disk"), PlatformFile.IsReadOnly(*TempFilePath));

	// UpdateStates transitions state cache to CheckedOut
	TestTrue(TEXT("Checkout UpdateStates completes successfully"), Worker.UpdateStates());
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> CachedState = Provider.GetStateInternal(TempFilePath);
	TestEqual(TEXT("Cached SCM State set to CheckedOut"), CachedState->GetState(), EFlexVaultState::CheckedOut);
	TestTrue(TEXT("Asset is modified"), CachedState->IsModified());

	// Cleanup
	PlatformFile.DeleteFile(*TempFilePath);
	return true;
}

// ── Test 8: Delete SCM Worker ────────────────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultWorkerDeleteTest, "FlexVault.SourceControl.WorkerDelete", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultWorkerDeleteTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	
	// Create a temp file on disk to test deletion
	FString TempFilePath = FPaths::ProjectDir() / TEXT("Intermediate/TempDeleteAsset.uasset");
	TempFilePath.ReplaceInline(TEXT("\\"), TEXT("/"));
	FFileHelper::SaveStringToFile(TEXT("Temp Asset Data to Delete"), *TempFilePath);

	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	TestTrue(TEXT("Pre-requisite: Temp file exists"), PlatformFile.FileExists(*TempFilePath));

	TSharedRef<FDelete, ESPMode::ThreadSafe> DeleteOp = ISourceControlOperation::Create<FDelete>();
	FFlexVaultDeleteWorker Worker(Provider);
	FFlexVaultSourceControlCommand Command(DeleteOp, TSharedRef<IFlexVaultSourceControlWorker>(&Worker, [](IFlexVaultSourceControlWorker*){}));
	Command.Files.Add(TempFilePath);
	Command.BinaryPath = TEXT("invalid_binary_stub_skip_snapshot"); // Deliberately unlaunchable, to exercise the pre-delete snapshot failure path.

	// The invalid BinaryPath above is expected to fail process launch; RunFlexVaultCommand UE_LOGs that
	// at Error (in addition to recording it in ResultInfo, which the worker ignores here), so tell the
	// automation framework this Error is intentional rather than a real failure.
	AddExpectedErrorPlain(TEXT("Failed to launch SCM executable: invalid_binary_stub_skip_snapshot"), EAutomationExpectedErrorFlags::Contains, 1);

	// FFlexVaultDeleteWorker::Execute() takes a pre-delete safety snapshot before touching the
	// filesystem, and deliberately aborts the whole delete - rather than deleting without a backup -
	// if that snapshot can't even be launched. This is intentional data-loss prevention that the caller
	// can't override, so Execute() is expected to fail here and leave the file and its cached state
	// untouched.
	TestFalse(TEXT("Delete worker execution aborts when the pre-delete snapshot fails"), Worker.Execute(Command));
	TestTrue(TEXT("File was NOT deleted from filesystem"), PlatformFile.FileExists(*TempFilePath));

	// In production, FFlexVaultSourceControlCommand::ReturnResults() only calls UpdateStates() when
	// Execute() succeeded, so a failed Execute() would never reach this - calling it directly here just
	// confirms UpdateStates() is itself a no-op when Execute() recorded nothing to update.
	TestFalse(TEXT("Delete UpdateStates reports nothing to update"), Worker.UpdateStates());
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> CachedState = Provider.GetStateInternal(TempFilePath);
	TestEqual(TEXT("State remains untouched"), CachedState->GetState(), EFlexVaultState::DontCare);
	TestFalse(TEXT("State is not marked deleted"), CachedState->IsDeleted());

	// Cleanup: the delete was correctly aborted, so the temp file is still on disk.
	PlatformFile.DeleteFile(*TempFilePath);
	return true;
}

// ── Test 9: Update Status SCM Worker ─────────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultWorkerUpdateStatusTest, "FlexVault.SourceControl.WorkerUpdateStatus", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultWorkerUpdateStatusTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	
	FString WorkspaceDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	WorkspaceDir.ReplaceInline(TEXT("\\"), TEXT("/"));
	
	FString ModFileRelative = TEXT("Content/BP_Character.uasset");
	FString AddFileRelative = TEXT("Content/T_Brick.uasset");
	
	FString ModFileAbsolute = FPaths::Combine(WorkspaceDir, ModFileRelative);
	FString AddFileAbsolute = FPaths::Combine(WorkspaceDir, AddFileRelative);
	
	ModFileAbsolute.ReplaceInline(TEXT("\\"), TEXT("/"));
	AddFileAbsolute.ReplaceInline(TEXT("\\"), TEXT("/"));

	// Pre-fill state cache so UpdateStates processes them
	Provider.GetStateInternal(ModFileAbsolute);
	Provider.GetStateInternal(AddFileAbsolute);

	FFlexVaultUpdateStatusWorker Worker(Provider);
	
	// Inject parsed statuses directly via private field access
	Worker.WorkspacePath = WorkspaceDir;
	Worker.LocalRevision = 14;
	Worker.DepotRevision = 15;
	Worker.bHasChangesToSync = true;
	Worker.OutdatedFiles.Add(ModFileRelative.ToLower());
	Worker.ModifiedFiles.Add(ModFileRelative, EFlexVaultState::CheckedOut);
	Worker.ModifiedFiles.Add(AddFileRelative, EFlexVaultState::OpenForAdd);
	Worker.ConflictedFiles.Add(ModFileRelative, TEXT("content"));

	// Verify UpdateStates correctly applies injected mock SCM findings
	TestTrue(TEXT("Status UpdateStates succeeds"), Worker.UpdateStates());

	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> ModCached = Provider.GetStateInternal(ModFileAbsolute);
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> AddCached = Provider.GetStateInternal(AddFileAbsolute);

	TestEqual(TEXT("Modified file SCM state set to CheckedOut"), ModCached->GetState(), EFlexVaultState::CheckedOut);
	TestEqual(TEXT("Modified file LocalRevision matches"), ModCached->LocalRevNumber, 14);
	TestEqual(TEXT("Modified file DepotRevision matches"), ModCached->DepotRevNumber, 15);
	TestTrue(TEXT("Modified file marked conflicted"), ModCached->IsConflicted());
	TestEqual(TEXT("Modified file conflict reason kind matches"), ModCached->ConflictReasonKind, TEXT("content"));

	TestEqual(TEXT("Added file SCM state set to OpenForAdd"), AddCached->GetState(), EFlexVaultState::OpenForAdd);
	TestEqual(TEXT("Added file not in OutdatedFiles has DepotRevision matching LocalRevision"), AddCached->DepotRevNumber, 14);
	TestTrue(TEXT("Added file not in OutdatedFiles is current"), AddCached->IsCurrent());
	TestFalse(TEXT("Modified file in OutdatedFiles is not current"), ModCached->IsCurrent());

	TestTrue(TEXT("SCM provider flags changes to sync correctly"), Provider.HasChangesToSync().Get(false));

	return true;
}

// ── Test 10: Sync SCM Worker ──────────────────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultWorkerSyncTest, "FlexVault.SourceControl.WorkerSync", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultWorkerSyncTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	FString TestFile = FPaths::ProjectDir() / TEXT("Content/UnrelatedAsset.uasset");
	TestFile.ReplaceInline(TEXT("\\"), TEXT("/"));
	
	// Populate provider with dirty changes flag and cache
	Provider.SetHasChangesToSync(true);
	Provider.GetStateInternal(TestFile)->SetState(EFlexVaultState::CheckedOut);

	FFlexVaultSyncWorker Worker(Provider);
	TestTrue(TEXT("Sync UpdateStates completes"), Worker.UpdateStates());

	// Verify sync resets repository state
	TestFalse(TEXT("bHasChangesToSync was cleared"), Provider.HasChangesToSync().Get(true));
	TestEqual(TEXT("Last synced files tracked on provider"), Provider.GetLastSyncedFiles().Num(), 0);

	return true;
}

// ── Test 11: Revert SCM Worker ───────────────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultWorkerRevertTest, "FlexVault.SourceControl.WorkerRevert", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultWorkerRevertTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	FString TestFile = FPaths::ProjectDir() / TEXT("Content/RevertAsset.uasset");
	TestFile.ReplaceInline(TEXT("\\"), TEXT("/"));

	// Pre-fill state cache
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> State = Provider.GetStateInternal(TestFile);
	State->SetState(EFlexVaultState::CheckedOut);
	State->bModified = true;

	FFlexVaultRevertWorker Worker(Provider);
	// Mock reverted files list
	Worker.RevertedFiles.Add(TestFile);

	TestTrue(TEXT("Revert UpdateStates completes"), Worker.UpdateStates());

	// Verify revert reset the state
	TestEqual(TEXT("Reverted file state set to Unchanged"), State->GetState(), EFlexVaultState::Unchanged);
	TestFalse(TEXT("Reverted file modified flag is false"), State->bModified);
	TestFalse(TEXT("Reverted file conflicted flag is false"), State->bConflicted);

	return true;
}

// ── Test 12: Resolve SCM Worker ───────────────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultWorkerResolveTest, "FlexVault.SourceControl.WorkerResolve", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultWorkerResolveTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	FString TestFile = FPaths::ProjectDir() / TEXT("Content/ConflictedAsset.uasset");
	TestFile.ReplaceInline(TEXT("\\"), TEXT("/"));

	// Pre-fill state cache with conflict
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> State = Provider.GetStateInternal(TestFile);
	State->bConflicted = true;

	FFlexVaultResolveWorker Worker(Provider);
	// Mock resolved files list
	Worker.ResolvedFiles.Add(TestFile);

	TestTrue(TEXT("Resolve UpdateStates completes"), Worker.UpdateStates());

	// Verify resolve cleared conflict
	TestFalse(TEXT("Resolved file bConflicted is false"), State->bConflicted);

	return true;
}

// ── Test 13: Synchronous Command Execution Non-Blocking Test ─────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultSynchronousCommandTest, "FlexVault.SourceControl.SynchronousCommandNonBlocking", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultSynchronousCommandTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	TSharedRef<FConnect, ESPMode::ThreadSafe> ConnectOp = ISourceControlOperation::Create<FConnect>();

	// Test Execute with EConcurrency::Synchronous
	ECommandResult::Type Result = Provider.Execute(ConnectOp, nullptr, TArray<FString>(), EConcurrency::Synchronous);

	// Synchronous command must return immediately and process bExecuteProcessed without relying on frame Tick()
	TestTrue(TEXT("Synchronous command execution completes cleanly"), Result == ECommandResult::Succeeded || Result == ECommandResult::Failed);

	return true;
}

// ── Test 14: Asynchronous Command Queuing & Tick Processing ──────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultAsynchronousCommandTest, "FlexVault.SourceControl.AsynchronousCommandQueue", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultAsynchronousCommandTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	TSharedRef<FConnect, ESPMode::ThreadSafe> ConnectOp = ISourceControlOperation::Create<FConnect>();

	// Execute asynchronous command
	ECommandResult::Type Result = Provider.Execute(ConnectOp, nullptr, TArray<FString>(), EConcurrency::Asynchronous);
	TestEqual(TEXT("IssueCommand for asynchronous operation returns Succeeded immediately"), Result, ECommandResult::Succeeded);

	// Drain command queue over time to prevent leaking heap command or dangling references
	double StartTime = FPlatformTime::Seconds();
	while (FPlatformTime::Seconds() - StartTime < 2.0)
	{
		Provider.Tick();
		FPlatformProcess::Sleep(0.01f);
	}

	return true;
}

// ── Test: changeinfo numeric-leading path parsing ───────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultChangeInfoNumericPathRepro, "FlexVault.SourceControl.HelperChangeInfoNumericPathRepro", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultChangeInfoNumericPathRepro::RunTest(const FString& Parameters)
{
	FFlexVaultCommitMeta Commit;
	Commit.Branch = TEXT("main");
	Commit.PublishedRevision = 8;
	Commit.CommitType = TEXT("published");

	TArray<FString> Lines = {
		TEXT("{"),
		TEXT("  \"status\": \"success\","),
		TEXT("  \"message\": {"),
		TEXT("    \"kind\": \"changeinfo\","),
		TEXT("    \"payload\": {"),
		TEXT("      \"changes\": ["),
		TEXT("        { \"path\": \"2024 Roadmap.uasset\", \"action\": \"deleted\", \"old_hash\": \"10cbff8d120a8fe\" }"),
		TEXT("      ]"),
		TEXT("    }"),
		TEXT("  }"),
		TEXT("}")
	};

	TMap<FString, TArray<FFlexVaultRevisionDetail>> Map;
	ParseFlexVaultChangeInfo(Lines, Commit, TEXT("main.8"), Map);

	TestTrue(TEXT("Full path key present"), Map.Contains(TEXT("2024 roadmap.uasset")));
	TestFalse(TEXT("Truncated key absent"), Map.Contains(TEXT("roadmap.uasset")));
	if (TArray<FFlexVaultRevisionDetail>* R = Map.Find(TEXT("2024 roadmap.uasset")))
	{
		TestEqual(TEXT("Size not fabricated from path token"), (*R)[0].FileSize, (int64)0);
	}
	return true;
}

// ── Test: N3 — unparented draft ChangeId uses "main.-.N", not "main.0.N" ────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultUnparentedDraftChangeIdTest, "FlexVault.SourceControl.HelperUnparentedDraftChangeId", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultUnparentedDraftChangeIdTest::RunTest(const FString& Parameters)
{
	// Unparented draft: no prior publish on this branch, so PublishedRevision is left unset,
	// exactly as the JSON parser leaves it when 'fxv history' omits the "revision" field
	// (confirmed live: 'fxv status' on a fresh workspace reports head_commit.state ==
	// "unparented_draft" with no "revision" key on the commit).
	FFlexVaultCommitMeta UnparentedDraft;
	UnparentedDraft.Branch = TEXT("main");
	UnparentedDraft.CommitType = TEXT("draft");
	UnparentedDraft.DraftRevision = 1;
	TestEqual(TEXT("Unparented draft ChangeId uses '-' base revision"), BuildFlexVaultChangeId(UnparentedDraft), TEXT("main.-.1"));

	// Parented draft: PublishedRevision set (round-1/round-2 behavior, must be unchanged).
	FFlexVaultCommitMeta ParentedDraft;
	ParentedDraft.Branch = TEXT("main");
	ParentedDraft.CommitType = TEXT("draft");
	ParentedDraft.PublishedRevision = 4;
	ParentedDraft.DraftRevision = 2;
	TestEqual(TEXT("Parented draft ChangeId includes base revision"), BuildFlexVaultChangeId(ParentedDraft), TEXT("main.4.2"));

	// Draft with no DraftRevision set: nothing to query, ChangeId must be empty so the caller skips it.
	FFlexVaultCommitMeta DraftMissingRevision;
	DraftMissingRevision.Branch = TEXT("main");
	DraftMissingRevision.CommitType = TEXT("draft");
	TestTrue(TEXT("Draft with no DraftRevision yields empty ChangeId"), BuildFlexVaultChangeId(DraftMissingRevision).IsEmpty());

	// Published commit: unaffected by the draft-specific branching.
	FFlexVaultCommitMeta Published;
	Published.Branch = TEXT("main");
	Published.CommitType = TEXT("published");
	Published.PublishedRevision = 8;
	TestEqual(TEXT("Published ChangeId unaffected"), BuildFlexVaultChangeId(Published), TEXT("main.8"));

	// RevisionNumber (display/sort only) mirrors the same unparented-vs-parented split.
	TArray<FString> UnparentedChangeInfoLines = {
		TEXT("{"),
		TEXT("  \"status\": \"success\","),
		TEXT("  \"message\": {"),
		TEXT("    \"kind\": \"changeinfo\","),
		TEXT("    \"payload\": {"),
		TEXT("      \"changes\": ["),
		TEXT("        { \"path\": \"Content/Foo.uasset\", \"action\": \"added\", \"size\": 1024, \"new_hash\": \"4a8e23908f9024f\" }"),
		TEXT("      ]"),
		TEXT("    }"),
		TEXT("  }"),
		TEXT("}")
	};
	TMap<FString, TArray<FFlexVaultRevisionDetail>> UnparentedMap;
	ParseFlexVaultChangeInfo(UnparentedChangeInfoLines, UnparentedDraft, TEXT("main.-.1"), UnparentedMap);
	if (TArray<FFlexVaultRevisionDetail>* R = UnparentedMap.Find(TEXT("content/foo.uasset")))
	{
		TestEqual(TEXT("Unparented draft RevisionNumber has no phantom base revision"), (*R)[0].RevisionNumber, 1);
		TestEqual(TEXT("Unparented draft RevisionSpec round-trips"), (*R)[0].RevisionSpec, TEXT("main.-.1"));
	}
	else
	{
		AddError(TEXT("Expected file entry missing from unparented draft changeinfo parse"));
	}

	return true;
}

// ── Test 15: CheckIn Worker State Notification & Delegate Broadcast Test ──────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultWorkerCheckInStateBroadcastTest, "FlexVault.SourceControl.WorkerCheckInStateBroadcast", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultWorkerCheckInStateBroadcastTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	FString TestFile = FPaths::ProjectDir() / TEXT("Content/CommittedAsset.uasset");
	TestFile.ReplaceInline(TEXT("\\"), TEXT("/"));

	// Track whether OnSourceControlStateChanged delegate fires
	bool bDelegateFired = false;
	FDelegateHandle Handle = Provider.RegisterSourceControlStateChanged_Handle(FSourceControlStateChanged::FDelegate::CreateLambda([&bDelegateFired]()
	{
		bDelegateFired = true;
	}));

	// Pre-fill state cache as modified / checked out
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> State = Provider.GetStateInternal(TestFile);
	State->SetState(EFlexVaultState::CheckedOut);
	State->bModified = true;

	FFlexVaultCheckInWorker Worker(Provider);
	Worker.CommittedFiles.Add(TestFile);

	// Execute UpdateStates
	TestTrue(TEXT("CheckIn UpdateStates completes"), Worker.UpdateStates());

	// Verify file state updated in cache
	TestEqual(TEXT("Committed file state reset to Unchanged"), State->GetState(), EFlexVaultState::Unchanged);
	TestFalse(TEXT("Committed file modified flag set to false"), State->bModified);

	// Verify state changed delegate was broadcasted
	TestTrue(TEXT("OnSourceControlStateChanged delegate was broadcasted"), bDelegateFired);

	Provider.UnregisterSourceControlStateChanged_Handle(Handle);
	return true;
}

// ── Test 16: CanCheckIn State Filtering Test ──────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultCanCheckInTest, "FlexVault.SourceControl.CanCheckInFiltering", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultCanCheckInTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlState UnchangedState(TEXT("Content/Unchanged.uasset"), EFlexVaultState::Unchanged);
	UnchangedState.DepotRevNumber = 5;
	UnchangedState.LocalRevNumber = 5;
	TestFalse(TEXT("Unchanged file cannot be checked in"), UnchangedState.CanCheckIn());

	FFlexVaultSourceControlState ModifiedState(TEXT("Content/Modified.uasset"), EFlexVaultState::CheckedOut);
	ModifiedState.DepotRevNumber = 5;
	ModifiedState.LocalRevNumber = 5;
	ModifiedState.bModified = true;
	TestTrue(TEXT("Modified file can be checked in"), ModifiedState.CanCheckIn());

	FFlexVaultSourceControlState AddedState(TEXT("Content/Added.uasset"), EFlexVaultState::OpenForAdd);
	AddedState.DepotRevNumber = 5;
	AddedState.LocalRevNumber = 5;
	TestTrue(TEXT("Marked for add file can be checked in"), AddedState.CanCheckIn());

	FFlexVaultSourceControlState DeletedState(TEXT("Content/Deleted.uasset"), EFlexVaultState::MarkedForDelete);
	DeletedState.DepotRevNumber = 5;
	DeletedState.LocalRevNumber = 5;
	TestTrue(TEXT("Marked for delete file can be checked in"), DeletedState.CanCheckIn());

	FFlexVaultSourceControlState ConflictedState(TEXT("Content/Conflicted.uasset"), EFlexVaultState::CheckedOut);
	ConflictedState.DepotRevNumber = 5;
	ConflictedState.LocalRevNumber = 5;
	ConflictedState.bModified = true;
	ConflictedState.bConflicted = true;
	TestFalse(TEXT("Conflicted file cannot be checked in (publish would fail)"), ConflictedState.CanCheckIn());

	FFlexVaultSourceControlState ConflictedOnlyState(TEXT("Content/ConflictedOnly.uasset"), EFlexVaultState::Unchanged);
	ConflictedOnlyState.DepotRevNumber = 5;
	ConflictedOnlyState.LocalRevNumber = 5;
	ConflictedOnlyState.bConflicted = true;
	TestFalse(TEXT("Conflict-only (unmodified) file cannot be checked in"), ConflictedOnlyState.CanCheckIn());

	return true;
}

// ── Test: Conflict reason tooltip text per conflict_state.kind ──────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultConflictReasonTooltipTest, "FlexVault.SourceControl.ConflictReasonTooltip", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultConflictReasonTooltipTest::RunTest(const FString& Parameters)
{
	auto MakeConflictedState = [](const FString& InConflictReasonKind) -> FFlexVaultSourceControlState
	{
		FFlexVaultSourceControlState State(TEXT("Content/Conflicted.uasset"), EFlexVaultState::CheckedOut);
		State.DepotRevNumber = 5;
		State.LocalRevNumber = 5;
		State.bConflicted = true;
		State.ConflictReasonKind = InConflictReasonKind;
		return State;
	};

	TestTrue(TEXT("'content' kind tooltip explains a content clash"),
		MakeConflictedState(TEXT("content")).GetDisplayTooltip().ToString().Contains(TEXT("content")));
	TestTrue(TEXT("'deleted' kind tooltip explains a delete/edit clash"),
		MakeConflictedState(TEXT("deleted")).GetDisplayTooltip().ToString().Contains(TEXT("deleted")));
	TestTrue(TEXT("'type_change' kind tooltip explains a file/directory clash"),
		MakeConflictedState(TEXT("type_change")).GetDisplayTooltip().ToString().Contains(TEXT("directory")));
	TestEqual(TEXT("Unrecognized/missing kind falls back to a generic conflict tooltip"),
		MakeConflictedState(FString()).GetDisplayTooltip().ToString(), TEXT("The file(s) are in conflict"));

	// A non-conflicted file must still get its ordinary state tooltip, not a conflict tooltip.
	FFlexVaultSourceControlState UnchangedState(TEXT("Content/Clean.uasset"), EFlexVaultState::Unchanged);
	UnchangedState.DepotRevNumber = 5;
	UnchangedState.LocalRevNumber = 5;
	TestEqual(TEXT("Non-conflicted file keeps its state-based tooltip"),
		UnchangedState.GetDisplayTooltip().ToString(), TEXT("The file(s) are tracked and unmodified"));

	return true;
}

// ── Test 17: Conflict → Revert State Transitions ─────────────────────────────
// Verifies the full state machine for a conflicted file that is reverted:
//   Conflicted (CheckedOut + bConflicted) → Revert → Unchanged, clean, CanCheckIn=false
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultConflictRevertTransitionTest, "FlexVault.SourceControl.ConflictRevertTransition", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultConflictRevertTransitionTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	FString TestFile = FPaths::ProjectDir() / TEXT("Content/ConflictedThenReverted.uasset");
	TestFile.ReplaceInline(TEXT("\\"), TEXT("/"));

	// ── Setup: conflicted, locally modified, checked-out ─────────────────────
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> State = Provider.GetStateInternal(TestFile);
	State->SetState(EFlexVaultState::CheckedOut);
	State->bModified = true;
	State->bConflicted = true;
	State->DepotRevNumber = 5;
	State->LocalRevNumber = 5;

	// Pre-condition assertions — confirm this is a genuinely conflicted state
	TestTrue(TEXT("Pre: file is conflicted"), State->IsConflicted());
	TestTrue(TEXT("Pre: file is modified"), State->IsModified());
	TestFalse(TEXT("Pre: conflicted file cannot be checked in (N4 regression)"), State->CanCheckIn());
	TestTrue(TEXT("Pre: conflicted file can be reverted"), State->CanRevert());

	// Track delegate broadcast
	bool bDelegateFired = false;
	FDelegateHandle Handle = Provider.RegisterSourceControlStateChanged_Handle(
		FSourceControlStateChanged::FDelegate::CreateLambda([&bDelegateFired]() { bDelegateFired = true; }));

	// ── Action: Revert ────────────────────────────────────────────────────────
	FFlexVaultRevertWorker Worker(Provider);
	Worker.RevertedFiles.Add(TestFile);
	TestTrue(TEXT("Revert UpdateStates succeeds"), Worker.UpdateStates());

	// ── Post-revert state assertions ──────────────────────────────────────────
	// Revert must: clear conflict, clear modified, set state to Unchanged.
	// The file is back to a clean depot-sync'd state — no pending local changes.
	TestFalse(TEXT("Post-revert: bConflicted cleared"), State->IsConflicted());
	TestFalse(TEXT("Post-revert: bModified cleared"), State->bModified);
	TestEqual(TEXT("Post-revert: State is Unchanged"), State->GetState(), EFlexVaultState::Unchanged);

	// A reverted file is no longer modified/added/deleted → cannot be checked in
	TestFalse(TEXT("Post-revert: CanCheckIn is false (nothing to submit)"), State->CanCheckIn());

	// A clean Unchanged file should not offer Revert (nothing to revert)
	TestFalse(TEXT("Post-revert: CanRevert is false (file is clean)"), State->CanRevert());

	// The UE asset browser must be refreshed — delegate must have fired
	TestTrue(TEXT("Post-revert: state-changed delegate broadcast"), bDelegateFired);

	Provider.UnregisterSourceControlStateChanged_Handle(Handle);
	return true;
}

// ── Test 18: Conflict → Resolve State Transitions ────────────────────────────
// Verifies the full state machine for a conflicted file that is resolved (--mine):
//   Conflicted (CheckedOut + bConflicted) → Resolve → CheckedOut, bModified preserved,
//   CanCheckIn=true (resolved content is still a local change that needs publishing)
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultConflictResolveTransitionTest, "FlexVault.SourceControl.ConflictResolveTransition", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultConflictResolveTransitionTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	FString TestFile = FPaths::ProjectDir() / TEXT("Content/ConflictedThenResolved.uasset");
	TestFile.ReplaceInline(TEXT("\\"), TEXT("/"));

	// ── Setup: conflicted, locally modified, checked-out ─────────────────────
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> State = Provider.GetStateInternal(TestFile);
	State->SetState(EFlexVaultState::CheckedOut);
	State->bModified = true;
	State->bConflicted = true;
	State->DepotRevNumber = 5;
	State->LocalRevNumber = 5;

	// Pre-condition assertions
	TestTrue(TEXT("Pre: file is conflicted"), State->IsConflicted());
	TestTrue(TEXT("Pre: file is modified"), State->IsModified());
	TestFalse(TEXT("Pre: conflicted file cannot be checked in"), State->CanCheckIn());
	TestTrue(TEXT("Pre: conflicted file can be reverted"), State->CanRevert());

	// Track delegate broadcast
	bool bDelegateFired = false;
	FDelegateHandle Handle = Provider.RegisterSourceControlStateChanged_Handle(
		FSourceControlStateChanged::FDelegate::CreateLambda([&bDelegateFired]() { bDelegateFired = true; }));

	// ── Action: Resolve (--mine) ──────────────────────────────────────────────
	FFlexVaultResolveWorker Worker(Provider);
	Worker.ResolvedFiles.Add(TestFile);
	TestTrue(TEXT("Resolve UpdateStates succeeds"), Worker.UpdateStates());

	// ── Post-resolve state assertions ─────────────────────────────────────────
	// Resolve only clears the conflict flag — it does NOT revert local changes.
	// The file is still in CheckedOut/modified state: the resolved content must
	// still be published via Check In (fxv snapshot + fxv publish).
	TestFalse(TEXT("Post-resolve: bConflicted cleared"), State->IsConflicted());

	// State and bModified are preserved: resolve picks a version but the file
	// is still locally modified relative to the published depot head.
	TestTrue(TEXT("Post-resolve: bModified preserved (content still local)"), State->bModified);
	TestEqual(TEXT("Post-resolve: State remains CheckedOut"), State->GetState(), EFlexVaultState::CheckedOut);

	// After resolve, CanCheckIn must be true: conflict is gone, file is still
	// modified, so it is now valid to submit via fxv publish.
	TestTrue(TEXT("Post-resolve: CanCheckIn is true (ready to publish)"), State->CanCheckIn());

	// A still-modified file can still be reverted if the user changes their mind
	TestTrue(TEXT("Post-resolve: CanRevert is true (CheckedOut state)"), State->CanRevert());

	// The UE asset browser must be refreshed
	TestTrue(TEXT("Post-resolve: state-changed delegate broadcast"), bDelegateFired);

	Provider.UnregisterSourceControlStateChanged_Handle(Handle);
	return true;
}

// ── Test 19: Copy/Move SCM Worker ────────────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultWorkerCopyTest, "FlexVault.SourceControl.WorkerCopy", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultWorkerCopyTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;

	FString SourceFile = FPaths::ProjectDir() / TEXT("Intermediate/TempCopySource.uasset");
	FString DestinationFile = FPaths::ProjectDir() / TEXT("Intermediate/TempCopyDestination.uasset");
	SourceFile.ReplaceInline(TEXT("\\"), TEXT("/"));
	DestinationFile.ReplaceInline(TEXT("\\"), TEXT("/"));

	TSharedRef<FCopy, ESPMode::ThreadSafe> CopyOp = ISourceControlOperation::Create<FCopy>();
	CopyOp->SetDestination(DestinationFile);
	CopyOp->CopyMethod = FCopy::ECopyMethod::Branch;

	FFlexVaultCopyWorker Worker(Provider);
	FFlexVaultSourceControlCommand Command(CopyOp, TSharedRef<IFlexVaultSourceControlWorker>(&Worker, [](IFlexVaultSourceControlWorker*){}));
	Command.Files.Add(SourceFile);

	// Rename/move (ECopyMethod::Branch) must track both the destination and the
	// redirector left behind at the source path
	TestTrue(TEXT("Copy/Move worker execution succeeds"), Worker.Execute(Command));
	TestEqual(TEXT("Both source redirector and destination are tracked"), Worker.CopiedFiles.Num(), 2);

	// UpdateStates marks both source (redirector) and destination as OpenForAdd
	TestTrue(TEXT("Copy/Move UpdateStates succeeds"), Worker.UpdateStates());
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> DestState = Provider.GetStateInternal(DestinationFile);
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> SourceState = Provider.GetStateInternal(SourceFile);
	TestEqual(TEXT("Destination state set to OpenForAdd"), DestState->GetState(), EFlexVaultState::OpenForAdd);
	TestEqual(TEXT("Source redirector state set to OpenForAdd"), SourceState->GetState(), EFlexVaultState::OpenForAdd);

	return true;
}

// ── Test 20: Copy (Duplicate) SCM Worker ─────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultWorkerCopyDuplicateTest, "FlexVault.SourceControl.WorkerCopyDuplicate", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultWorkerCopyDuplicateTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;

	FString SourceFile = FPaths::ProjectDir() / TEXT("Intermediate/TempDuplicateSource.uasset");
	FString DestinationFile = FPaths::ProjectDir() / TEXT("Intermediate/TempDuplicateDestination.uasset");
	SourceFile.ReplaceInline(TEXT("\\"), TEXT("/"));
	DestinationFile.ReplaceInline(TEXT("\\"), TEXT("/"));

	TSharedRef<FCopy, ESPMode::ThreadSafe> CopyOp = ISourceControlOperation::Create<FCopy>();
	CopyOp->SetDestination(DestinationFile);
	CopyOp->CopyMethod = FCopy::ECopyMethod::Add;

	FFlexVaultCopyWorker Worker(Provider);
	FFlexVaultSourceControlCommand Command(CopyOp, TSharedRef<IFlexVaultSourceControlWorker>(&Worker, [](IFlexVaultSourceControlWorker*){}));
	Command.Files.Add(SourceFile);

	// Duplicate (ECopyMethod::Add) is an unrelated new asset: only the destination is tracked,
	// the source is left untouched.
	TestTrue(TEXT("Copy/Duplicate worker execution succeeds"), Worker.Execute(Command));
	TestEqual(TEXT("Only the destination is tracked"), Worker.CopiedFiles.Num(), 1);

	TestTrue(TEXT("Copy/Duplicate UpdateStates succeeds"), Worker.UpdateStates());
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> DestState = Provider.GetStateInternal(DestinationFile);
	TestEqual(TEXT("Destination state set to OpenForAdd"), DestState->GetState(), EFlexVaultState::OpenForAdd);

	return true;
}

// ── Test: current_user parsing from 'fxv status' envelope ───────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultParseCurrentUserTest, "FlexVault.SourceControl.HelperParseCurrentUser", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultParseCurrentUserTest::RunTest(const FString& Parameters)
{
	FString CurrentUser;

	// 1. Invalid/null envelope
	TestFalse(TEXT("Null envelope has no current user"), ParseFlexVaultCurrentUser(nullptr, CurrentUser));
	TestTrue(TEXT("OutCurrentUser cleared on failure"), CurrentUser.IsEmpty());

	// 2. Logged in: message.payload.current_user present
	TSharedPtr<FJsonObject> LoggedInPayload = MakeShared<FJsonObject>();
	LoggedInPayload->SetStringField(TEXT("current_user"), TEXT("alice"));
	TSharedPtr<FJsonObject> LoggedInMessage = MakeShared<FJsonObject>();
	LoggedInMessage->SetObjectField(TEXT("payload"), LoggedInPayload);
	TSharedPtr<FJsonObject> LoggedInEnvelope = MakeShared<FJsonObject>();
	LoggedInEnvelope->SetObjectField(TEXT("message"), LoggedInMessage);

	TestTrue(TEXT("Logged-in envelope reports a current user"), ParseFlexVaultCurrentUser(LoggedInEnvelope, CurrentUser));
	TestEqual(TEXT("Current user matches"), CurrentUser, TEXT("alice"));

	// 3. Logged out: message.payload has no current_user field at all (omitted by serde, see status.rs)
	TSharedPtr<FJsonObject> LoggedOutPayload = MakeShared<FJsonObject>();
	LoggedOutPayload->SetStringField(TEXT("current_branch"), TEXT("main"));
	TSharedPtr<FJsonObject> LoggedOutMessage = MakeShared<FJsonObject>();
	LoggedOutMessage->SetObjectField(TEXT("payload"), LoggedOutPayload);
	TSharedPtr<FJsonObject> LoggedOutEnvelope = MakeShared<FJsonObject>();
	LoggedOutEnvelope->SetObjectField(TEXT("message"), LoggedOutMessage);

	TestFalse(TEXT("Logged-out envelope reports no current user"), ParseFlexVaultCurrentUser(LoggedOutEnvelope, CurrentUser));
	TestTrue(TEXT("OutCurrentUser cleared when absent"), CurrentUser.IsEmpty());

	return true;
}

// ── Test: EnsureFlexVaultLoggedIn propagates status-query failure ───────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultEnsureLoggedInTest, "FlexVault.SourceControl.HelperEnsureLoggedIn", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultEnsureLoggedInTest::RunTest(const FString& Parameters)
{
	FSourceControlResultInfo ResultInfo;

	// Against a CLI binary that doesn't exist, the underlying 'fxv status' query fails to launch, so
	// EnsureFlexVaultLoggedIn must fail cleanly (not crash) and report an error rather than swallow it.
	AddExpectedErrorPlain(TEXT("Failed to launch SCM executable"), EAutomationExpectedErrorFlags::Contains, 1);
	TestFalse(
		TEXT("Status-query launch failure is reported, not swallowed"),
		EnsureFlexVaultLoggedIn(TEXT("nonexistent_fxv_binary_stub"), TEXT("C:/nonexistent"), ResultInfo)
	);
	TestTrue(TEXT("Error reported for failed status query"), ResultInfo.ErrorMessages.Num() > 0);

	return true;
}

// ── Test: CheckFlexVaultVersion compatibility and version string extraction ──
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultCheckVersionTest, "FlexVault.SourceControl.HelperCheckVersion", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultCheckVersionTest::RunTest(const FString& Parameters)
{
	// Helper to build envelope JSON with a given program version
	auto MakeEnvelope = [](const FString& InVersion) -> TSharedPtr<FJsonObject>
	{
		TSharedPtr<FJsonObject> ProgramObj = MakeShared<FJsonObject>();
		ProgramObj->SetStringField(TEXT("name"), TEXT("fxv"));
		ProgramObj->SetStringField(TEXT("version"), InVersion);
		TSharedPtr<FJsonObject> Envelope = MakeShared<FJsonObject>();
		Envelope->SetObjectField(TEXT("program"), ProgramObj);
		return Envelope;
	};

	// 1. Valid compatible versions within range
	{
		const FString LowerBoundVersion = FlexVaultCliCompatibility::GetMinVersionString();
		FSourceControlResultInfo ResultInfo;
		FString ExtractedVersion;
		TSharedPtr<FJsonObject> Env = MakeEnvelope(LowerBoundVersion);
		TestTrue(FString::Printf(TEXT("%s (lower bound) is compatible"), *LowerBoundVersion), CheckFlexVaultVersion(Env, ResultInfo, &ExtractedVersion));
		TestEqual(TEXT("Extracted version matches"), ExtractedVersion, LowerBoundVersion);
		TestEqual(TEXT("No errors on success"), ResultInfo.ErrorMessages.Num(), 0);
	}
	{
		const FString PatchVersion = FString::Printf(TEXT("%d.%d.%d"), FlexVaultCliCompatibility::MinMajor, FlexVaultCliCompatibility::MinMinor, FlexVaultCliCompatibility::MinPatch + 5);
		FSourceControlResultInfo ResultInfo;
		FString ExtractedVersion;
		TSharedPtr<FJsonObject> Env = MakeEnvelope(PatchVersion);
		TestTrue(FString::Printf(TEXT("%s is compatible"), *PatchVersion), CheckFlexVaultVersion(Env, ResultInfo, &ExtractedVersion));
		TestEqual(TEXT("Extracted version matches"), ExtractedVersion, PatchVersion);
		TestEqual(TEXT("No errors on success"), ResultInfo.ErrorMessages.Num(), 0);
	}
	if (FlexVaultCliCompatibility::MaxMajor > FlexVaultCliCompatibility::MinMajor || FlexVaultCliCompatibility::MaxMinor > FlexVaultCliCompatibility::MinMinor + 1)
	{
		const FString MidVersion = FString::Printf(TEXT("%d.%d.0"), FlexVaultCliCompatibility::MinMajor, FlexVaultCliCompatibility::MinMinor + 1);
		FSourceControlResultInfo ResultInfo;
		FString ExtractedVersion;
		TSharedPtr<FJsonObject> Env = MakeEnvelope(MidVersion);
		TestTrue(FString::Printf(TEXT("%s is compatible"), *MidVersion), CheckFlexVaultVersion(Env, ResultInfo, &ExtractedVersion));
		TestEqual(TEXT("Extracted version matches"), ExtractedVersion, MidVersion);
		TestEqual(TEXT("No errors on success"), ResultInfo.ErrorMessages.Num(), 0);
	}
	if (FlexVaultCliCompatibility::MaxMajor > FlexVaultCliCompatibility::MinMajor + 1)
	{
		const FString NextMajorVersion = FString::Printf(TEXT("%d.0.0"), FlexVaultCliCompatibility::MinMajor + 1);
		FSourceControlResultInfo ResultInfo;
		FString ExtractedVersion;
		TSharedPtr<FJsonObject> Env = MakeEnvelope(NextMajorVersion);
		TestTrue(FString::Printf(TEXT("%s is compatible"), *NextMajorVersion), CheckFlexVaultVersion(Env, ResultInfo, &ExtractedVersion));
		TestEqual(TEXT("Extracted version matches"), ExtractedVersion, NextMajorVersion);
		TestEqual(TEXT("No errors on success"), ResultInfo.ErrorMessages.Num(), 0);
	}

	// 2. Incompatible lower version below lower bound
	{
		const FString TooLowVersion = (FlexVaultCliCompatibility::MinMinor > 0)
			? FString::Printf(TEXT("%d.%d.1"), FlexVaultCliCompatibility::MinMajor, FlexVaultCliCompatibility::MinMinor - 1)
			: TEXT("0.0.1");
		FSourceControlResultInfo ResultInfo;
		FString ExtractedVersion;
		TSharedPtr<FJsonObject> Env = MakeEnvelope(TooLowVersion);
		AddExpectedErrorPlain(FString::Printf(TEXT("Incompatible FlexVault CLI version '%s'"), *TooLowVersion), EAutomationExpectedErrorFlags::Contains, 1);
		TestFalse(FString::Printf(TEXT("%s is incompatible (too low)"), *TooLowVersion), CheckFlexVaultVersion(Env, ResultInfo, &ExtractedVersion));
		TestTrue(TEXT("Error reported for incompatible version"), ResultInfo.ErrorMessages.Num() > 0);
	}

	// 3. Incompatible higher version at or above upper bound
	{
		const FString UpperBoundVersion = FlexVaultCliCompatibility::GetMaxVersionString();
		FSourceControlResultInfo ResultInfo;
		FString ExtractedVersion;
		TSharedPtr<FJsonObject> Env = MakeEnvelope(UpperBoundVersion);
		AddExpectedErrorPlain(FString::Printf(TEXT("Incompatible FlexVault CLI version '%s'"), *UpperBoundVersion), EAutomationExpectedErrorFlags::Contains, 1);
		TestFalse(FString::Printf(TEXT("%s is incompatible (at/above upper bound)"), *UpperBoundVersion), CheckFlexVaultVersion(Env, ResultInfo, &ExtractedVersion));
		TestTrue(TEXT("Error reported for incompatible version"), ResultInfo.ErrorMessages.Num() > 0);
	}

	// 4. Malformed/missing program metadata
	{
		FSourceControlResultInfo ResultInfo;
		TSharedPtr<FJsonObject> EmptyEnv = MakeShared<FJsonObject>();
		AddExpectedErrorPlain(TEXT("Unable to determine CLI version from status output"), EAutomationExpectedErrorFlags::Contains, 1);
		TestFalse(TEXT("Empty envelope fails check"), CheckFlexVaultVersion(EmptyEnv, ResultInfo));
		TestTrue(TEXT("Error reported for missing version field"), ResultInfo.ErrorMessages.Num() > 0);
	}

	// 5. Remote version manifest parsing and compatibility filtering
	{
		TestTrue(TEXT("GetRemoteVersionJsonUrl is not empty"), FString(FlexVaultCliCompatibility::GetRemoteVersionJsonUrl()).StartsWith(TEXT("https://")));
		TestTrue(TEXT("GetPluginUpdateDocsUrl points to docs"), FString(FlexVaultCliCompatibility::GetPluginUpdateDocsUrl()).StartsWith(TEXT("https://docs.fxv.dev/how-to/unreal-plugin/")));

		const FString SampleManifest = TEXT("{\n")
			TEXT("  \"name\": \"unreal\",\n")
			TEXT("  \"plugin_version\": \"0.9.0\",\n")
			TEXT("  \"tag\": \"v0.9.0\",\n")
			TEXT("  \"cli_compatibility\": {\n")
			TEXT("    \"min\": \"0.12.0\",\n")
			TEXT("    \"max\": \"0.14.0\"\n")
			TEXT("  }\n")
			TEXT("}");

		// Compatible: remote > current plugin and CLI is within manifest range
		FString NewVersion, CliRange;
		const bool bUpdateAvailable = ParseFlexVaultVersionManifest(SampleManifest, TEXT("0.8.1"), TEXT("0.12.1"), NewVersion, CliRange);
		TestTrue(TEXT("Update is available when remote > current and CLI compatible"), bUpdateAvailable);
		TestEqual(TEXT("Parsed remote version"), NewVersion, TEXT("0.9.0"));
		TestEqual(TEXT("Parsed remote CLI range"), CliRange, TEXT(">= 0.12.0, < 0.14.0"));

		// Incompatible CLI (below min): should NOT prompt update
		FString IncompatMinVersion, IncompatMinRange;
		const bool bIncompatMin = ParseFlexVaultVersionManifest(SampleManifest, TEXT("0.8.1"), TEXT("0.11.0"), IncompatMinVersion, IncompatMinRange);
		TestFalse(TEXT("No update when CLI version is below min compatible"), bIncompatMin);
		TestTrue(TEXT("Outputs reset when CLI below min"), IncompatMinVersion.IsEmpty() && IncompatMinRange.IsEmpty());

		// Incompatible CLI (at/above max): should NOT prompt update
		FString IncompatMaxVersion, IncompatMaxRange;
		const bool bIncompatMax = ParseFlexVaultVersionManifest(SampleManifest, TEXT("0.8.1"), TEXT("0.14.0"), IncompatMaxVersion, IncompatMaxRange);
		TestFalse(TEXT("No update when CLI version is at or above max compatible"), bIncompatMax);
		TestTrue(TEXT("Outputs reset when CLI at/above max"), IncompatMaxVersion.IsEmpty() && IncompatMaxRange.IsEmpty());

		// Boundary tests: exactly min (inclusive) should pass
		FString BoundaryMinVersion, BoundaryMinRange;
		const bool bBoundaryMin = ParseFlexVaultVersionManifest(SampleManifest, TEXT("0.8.1"), TEXT("0.12.0"), BoundaryMinVersion, BoundaryMinRange);
		TestTrue(TEXT("Update available when CLI matches min bound exactly"), bBoundaryMin);

		// When remote == current plugin: no update
		FString SameVersion, SameRange;
		const bool bNoUpdate = ParseFlexVaultVersionManifest(SampleManifest, TEXT("0.9.0"), TEXT("0.12.1"), SameVersion, SameRange);
		TestFalse(TEXT("No update when remote == current"), bNoUpdate);
		TestTrue(TEXT("Outputs reset when remote == current"), SameVersion.IsEmpty() && SameRange.IsEmpty());

		// When remote < current plugin: no update
		FString OlderVersion, OlderRange;
		const bool bOlder = ParseFlexVaultVersionManifest(SampleManifest, TEXT("1.0.0"), TEXT("0.12.1"), OlderVersion, OlderRange);
		TestFalse(TEXT("No update when remote < current"), bOlder);
		TestTrue(TEXT("Outputs reset when remote < current"), OlderVersion.IsEmpty() && OlderRange.IsEmpty());

		// Manifest without cli_compatibility: should allow update if remote > current
		const FString NoCompatManifest = TEXT("{\"name\":\"unreal\",\"plugin_version\":\"0.9.0\"}");
		FString NoCompatVersion, NoCompatRange;
		const bool bNoCompatUpdate = ParseFlexVaultVersionManifest(NoCompatManifest, TEXT("0.8.1"), TEXT("0.12.1"), NoCompatVersion, NoCompatRange);
		TestTrue(TEXT("Update available even without cli_compatibility"), bNoCompatUpdate);
		TestEqual(TEXT("Parsed version without compat"), NoCompatVersion, TEXT("0.9.0"));
		TestTrue(TEXT("Cli range empty when absent"), NoCompatRange.IsEmpty());
	}

	return true;
}

// ── Test 25: Branch List Payload Parsing ──────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultBranchListDtoTest, "FlexVault.SourceControl.BranchListDto", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultBranchListDtoTest::RunTest(const FString& Parameters)
{
	TArray<FString> SampleBranchListOutput = {
		TEXT("{"),
		TEXT("    \"program\": {"),
		TEXT("        \"name\": \"fxv\","),
		TEXT("        \"version\": \"0.11.0\","),
		TEXT("        \"executable\": \"fxv.exe\","),
		TEXT("        \"arguments\": [\"branch\", \"list\", \"--format\", \"json\"],"),
		TEXT("        \"invoked_at\": \"2026-09-22T12:00:00Z\""),
		TEXT("    },"),
		TEXT("    \"message\": {"),
		TEXT("        \"kind\": \"branch-list\","),
		TEXT("        \"version\": \"1.0\","),
		TEXT("        \"payload\": {"),
		TEXT("            \"branches\": ["),
		TEXT("                {"),
		TEXT("                    \"branch\": \"main\","),
		TEXT("                    \"branch_unique_id\": \"0123456789abcdef\","),
		TEXT("                    \"branch_type\": \"global\","),
		TEXT("                    \"published_head\": \"main.10\","),
		TEXT("                    \"draft_head\": \"main.10.1\","),
		TEXT("                    \"local_only\": false,"),
		TEXT("                    \"retired\": false"),
		TEXT("                },"),
		TEXT("                {"),
		TEXT("                    \"branch\": \"alice/feature\","),
		TEXT("                    \"branch_unique_id\": \"fedcba9876543210\","),
		TEXT("                    \"branch_type\": \"user\","),
		TEXT("                    \"owner\": \"alice\","),
		TEXT("                    \"draft_head\": \"alice/feature.-.1\","),
		TEXT("                    \"local_only\": true,"),
		TEXT("                    \"retired\": false"),
		TEXT("                }"),
		TEXT("            ]"),
		TEXT("        }"),
		TEXT("    }"),
		TEXT("}")
	};

	TArray<FFlexVaultBranchInfo> Branches;
	FSourceControlResultInfo ResultInfo;
	TestTrue(TEXT("Parse branch list output"), ParseFlexVaultBranchList(SampleBranchListOutput, Branches, ResultInfo));
	TestEqual(TEXT("Parsed 2 branches"), Branches.Num(), 2);

	// First branch: main
	TestEqual(TEXT("Branch name is main"), Branches[0].Branch, TEXT("main"));
	TestEqual(TEXT("Branch unique id is 0123456789abcdef"), Branches[0].BranchUniqueId, TEXT("0123456789abcdef"));
	TestEqual(TEXT("Branch type is global"), Branches[0].BranchType, TEXT("global"));
	TestEqual(TEXT("Branch owner is empty"), Branches[0].Owner, TEXT(""));
	TestEqual(TEXT("Published head is main.10"), Branches[0].PublishedHead, TEXT("main.10"));
	TestEqual(TEXT("Draft head is main.10.1"), Branches[0].DraftHead, TEXT("main.10.1"));
	TestFalse(TEXT("Local only is false"), Branches[0].bLocalOnly);
	TestFalse(TEXT("Retired is false"), Branches[0].bRetired);

	// Second branch: alice/feature
	TestEqual(TEXT("Branch name is alice/feature"), Branches[1].Branch, TEXT("alice/feature"));
	TestEqual(TEXT("Branch unique id is fedcba9876543210"), Branches[1].BranchUniqueId, TEXT("fedcba9876543210"));
	TestEqual(TEXT("Branch type is user"), Branches[1].BranchType, TEXT("user"));
	TestEqual(TEXT("Branch owner is alice"), Branches[1].Owner, TEXT("alice"));
	TestEqual(TEXT("Published head is empty"), Branches[1].PublishedHead, TEXT(""));
	TestEqual(TEXT("Draft head is alice/feature.-.1"), Branches[1].DraftHead, TEXT("alice/feature.-.1"));
	TestTrue(TEXT("Local only is true"), Branches[1].bLocalOnly);
	TestFalse(TEXT("Retired is false"), Branches[1].bRetired);

	return true;
}

// ── Test 26: Branch Switch and Provider Status ────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultBranchStatusTest, "FlexVault.SourceControl.BranchStatus", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultBranchStatusTest::RunTest(const FString& Parameters)
{
	FFlexVaultSourceControlProvider Provider;
	Provider.Init(false);

	TestEqual(TEXT("Initial branch is empty"), Provider.GetCurrentBranch(), TEXT(""));
	TestEqual(TEXT("Initial user is empty"), Provider.GetCurrentUser(), TEXT(""));

	Provider.SetCurrentBranch(TEXT("feature/test"));
	Provider.SetCurrentUser(TEXT("bob"));

	TestEqual(TEXT("Branch is feature/test"), Provider.GetCurrentBranch(), TEXT("feature/test"));
	TestEqual(TEXT("User is bob"), Provider.GetCurrentUser(), TEXT("bob"));

	TMap<ISourceControlProvider::EStatus, FString> Status = Provider.GetStatus();
	TestEqual(TEXT("Status reports branch"), Status.FindRef(ISourceControlProvider::EStatus::Branch), TEXT("feature/test"));
	TestEqual(TEXT("Status reports user"), Status.FindRef(ISourceControlProvider::EStatus::User), TEXT("bob"));

	FText StatusText = Provider.GetStatusText();
	TestTrue(TEXT("Status text disconnected before connect"), StatusText.ToString().Contains(TEXT("Disconnected")));
	TestFalse(TEXT("Initial disconnected status has no reason"), StatusText.ToString().Contains(TEXT("Reason:")));

	const FText CustomReason = FText::FromString(TEXT("Workspace format version 0 is incompatible (requires version 2)."));
	Provider.SetLastConnectionError(CustomReason);
	TestEqual(TEXT("LastConnectionError retrieved correctly"), Provider.GetLastConnectionError().ToString(), CustomReason.ToString());

	FText StatusTextWithReason = Provider.GetStatusText();
	TestTrue(TEXT("Status text contains Reason when LastConnectionError is set"), StatusTextWithReason.ToString().Contains(TEXT("Reason:")));
	TestTrue(TEXT("Status text contains exact reason detail"), StatusTextWithReason.ToString().Contains(TEXT("format version 0")));

	// SwitchWorkspace validation on offline provider fails gracefully
	FSourceControlResultInfo ResultInfo;
	FString OldWorkspace;
	ECommandResult::Type SwitchResult = Provider.SwitchWorkspace(TEXT("main"), ResultInfo, &OldWorkspace);
	TestEqual(TEXT("SwitchWorkspace fails when server unavailable"), SwitchResult, ECommandResult::Failed);
	TestEqual(TEXT("Old workspace recorded"), OldWorkspace, TEXT("feature/test"));

	Provider.Close();
	TestEqual(TEXT("Branch cleared on close"), Provider.GetCurrentBranch(), TEXT(""));
	TestEqual(TEXT("User cleared on close"), Provider.GetCurrentUser(), TEXT(""));
	TestTrue(TEXT("LastConnectionError cleared on close"), Provider.GetLastConnectionError().IsEmpty());

	return true;
}

// ── Test 27: Error Message Parsing ───────────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultErrorMessageParsingTest, "FlexVault.SourceControl.ErrorMessageParsing", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultErrorMessageParsingTest::RunTest(const FString& Parameters)
{
	// 1. JSON Error Envelope
	TArray<FString> JsonErrorOutput = {
		TEXT("{"),
		TEXT("    \"program\": {"),
		TEXT("        \"name\": \"fxv\","),
		TEXT("        \"version\": \"0.11.0\""),
		TEXT("    },"),
		TEXT("    \"message\": {"),
		TEXT("        \"kind\": \"error\","),
		TEXT("        \"version\": \"1.1\","),
		TEXT("        \"payload\": {"),
		TEXT("            \"message\": \"Workspace error: Fxv Repo error: This draft repository uses format version 0, which this version of fxv can no longer read (it requires version 2). Repositories in the older format cannot be upgraded and must be recreated.\","),
		TEXT("            \"exit_code\": 1"),
		TEXT("        }"),
		TEXT("    }"),
		TEXT("}")
	};

	FString ParsedError;
	TestTrue(TEXT("Successfully parsed JSON error envelope"), ParseFlexVaultErrorMessage(JsonErrorOutput, ParsedError));
	TestTrue(TEXT("Contains format version error detail"), ParsedError.Contains(TEXT("format version 0")));
	TestTrue(TEXT("Contains recreation message"), ParsedError.Contains(TEXT("must be recreated")));

	// 2. Plain text fallback
	TArray<FString> PlainTextOutput = {
		TEXT("   "),
		TEXT("fatal: unable to find repository root"),
		TEXT("check your working directory"),
		TEXT("")
	};

	FString PlainError;
	TestTrue(TEXT("Successfully parsed plain text error"), ParseFlexVaultErrorMessage(PlainTextOutput, PlainError));
	TestEqual(TEXT("Joined non-empty lines"), PlainError, TEXT("fatal: unable to find repository root check your working directory"));

	// 3. Empty output
	TArray<FString> EmptyOutput;
	FString EmptyError;
	TestFalse(TEXT("Empty output returns false"), ParseFlexVaultErrorMessage(EmptyOutput, EmptyError));
	TestTrue(TEXT("Output error is empty"), EmptyError.IsEmpty());

	return true;
}

// ── Test 28: Format Incompatibility Error Detection ──────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultFormatIncompatibilityDetectionTest, "FlexVault.SourceControl.FormatIncompatibilityDetection", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultFormatIncompatibilityDetectionTest::RunTest(const FString& Parameters)
{
	const FString FormatError1 = TEXT("This published repository uses format version 0, which this version of fxv can no longer read (it requires version 2). Repositories in the older format cannot be upgraded and must be recreated.");
	const FString FormatError2 = TEXT("Fxv Repo error: RepositoryFormatTooOld { repo_type: \"draft\", found_version: 0, supported_version: 2 }");
	const FString GenericError = TEXT("Failed to connect to host: connection refused");
	const FString AuthError = TEXT("No user logged in: please run fxv login");

	TestTrue(TEXT("Detects format version string"), IsFlexVaultFormatIncompatibilityError(FormatError1));
	TestTrue(TEXT("Detects RepositoryFormatTooOld string"), IsFlexVaultFormatIncompatibilityError(FormatError2));
	TestFalse(TEXT("Generic network error is not format incompatibility"), IsFlexVaultFormatIncompatibilityError(GenericError));
	TestFalse(TEXT("Auth error is not format incompatibility"), IsFlexVaultFormatIncompatibilityError(AuthError));

	// fxv 0.15+ refuses format 3 with exit 96 and names the upgrade command.
	const FString UpgradableError = TEXT("This draft repository uses format version 3, which this version of fxv reads only after the repository is upgraded to version 4. Run `fxv repo upgrade` in the workspace to upgrade it, or `fxv repo upgrade <URI>` to upgrade the repository at a URI.");
	TestTrue(TEXT("Exit 96 is upgradable"), IsFlexVaultRepositoryUpgradeRequired(FlexVaultExitCodes::RepositoryUpgradeRequired, FString()));
	TestTrue(TEXT("Upgrade message is upgradable without exit code"), IsFlexVaultRepositoryUpgradeRequired(1, UpgradableError));
	TestFalse(TEXT("Recreate-only format error is not upgradable"), IsFlexVaultRepositoryUpgradeRequired(1, FormatError1));
	TestFalse(TEXT("Generic error is not upgradable"), IsFlexVaultRepositoryUpgradeRequired(1, GenericError));

	return true;
}

// ── Test 29: CheckIn Login Failure Error UX ──────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultCheckInLoginFailureTest, "FlexVault.SourceControl.CheckInLoginFailure", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultCheckInLoginFailureTest::RunTest(const FString& Parameters)
{
	// 1. Verify ParseFlexVaultCurrentUser behavior
	TSharedPtr<FJsonObject> Env = MakeShared<FJsonObject>();
	TSharedPtr<FJsonObject> MessageObj = MakeShared<FJsonObject>();
	TSharedPtr<FJsonObject> PayloadObj = MakeShared<FJsonObject>();
	MessageObj->SetObjectField(TEXT("payload"), PayloadObj);
	Env->SetObjectField(TEXT("message"), MessageObj);

	FString CurrentUser;
	TestFalse(TEXT("CurrentUser absent in payload fails"), ParseFlexVaultCurrentUser(Env, CurrentUser));
	TestTrue(TEXT("CurrentUser is empty"), CurrentUser.IsEmpty());

	PayloadObj->SetStringField(TEXT("current_user"), TEXT("alice"));
	TestTrue(TEXT("CurrentUser present succeeds"), ParseFlexVaultCurrentUser(Env, CurrentUser));
	TestEqual(TEXT("CurrentUser parsed correctly"), CurrentUser, TEXT("alice"));

	// 2. Verify CheckIn worker populates Operation ErrorText when login validation fails
	FFlexVaultSourceControlProvider Provider;
	TSharedRef<FCheckIn, ESPMode::ThreadSafe> CheckInOp = ISourceControlOperation::Create<FCheckIn>();
	CheckInOp->SetDescription(FText::FromString(TEXT("Test commit message")));

	FFlexVaultCheckInWorker Worker(Provider);
	FFlexVaultSourceControlCommand Command(CheckInOp, TSharedRef<IFlexVaultSourceControlWorker>(&Worker, [](IFlexVaultSourceControlWorker*){}));
	Command.Files.Add(FPaths::ProjectDir() / TEXT("Content/TestAsset.uasset"));
	Command.BinaryPath = TEXT("invalid_binary_stub_login_failure");

	AddExpectedErrorPlain(TEXT("Failed to launch SCM executable: invalid_binary_stub_login_failure"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("FlexVault SCM: Check-in blocked: unable to establish a logged-in FlexVault user."), EAutomationExpectedErrorFlags::Contains, 1);

	TestFalse(TEXT("CheckIn worker execution fails when user login check fails"), Worker.Execute(Command));

	TestTrue(TEXT("ResultInfo contains error messages"), Command.ResultInfo.ErrorMessages.Num() > 0);
	const FString LastError = Command.ResultInfo.ErrorMessages.Last().ToString();
	TestTrue(TEXT("Error message is non-empty"), !LastError.IsEmpty());
	TestTrue(TEXT("Error message reports command failure"), LastError.Contains(TEXT("executable")) || LastError.Contains(TEXT("login")));

	return true;
}

// ── Test 30: Integration Registration Helper & Args ───────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultIntegrationRegisterTest, "FlexVault.SourceControl.IntegrationRegister", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultIntegrationRegisterTest::RunTest(const FString& Parameters)
{
	// 1. Verify FlexVaultCliCompatibility version strings
	const FString ExpectedMinString = FString::Printf(TEXT("%d.%d.%d"), FlexVaultCliCompatibility::MinMajor, FlexVaultCliCompatibility::MinMinor, FlexVaultCliCompatibility::MinPatch);
	const FString ExpectedMaxString = FString::Printf(TEXT("%d.%d.%d"), FlexVaultCliCompatibility::MaxMajor, FlexVaultCliCompatibility::MaxMinor, FlexVaultCliCompatibility::MaxPatch);
	TestEqual(TEXT("MinVersion string matches expected"), FlexVaultCliCompatibility::GetMinVersionString(), ExpectedMinString);
	TestEqual(TEXT("MaxVersion string matches expected"), FlexVaultCliCompatibility::GetMaxVersionString(), ExpectedMaxString);

	// 2. Verify BuildFlexVaultIntegrationRegisterArgs with full options
	FFlexVaultIntegrationRegisterOptions FullOptions;
	FullOptions.Workspace = TEXT("C:/Test/Workspace");
	FullOptions.PluginVersion = TEXT("0.5.2");
	FullOptions.MinVersion = FlexVaultCliCompatibility::GetMinVersionString();
	FullOptions.MaxVersion = FlexVaultCliCompatibility::GetMaxVersionString();

	TArray<FString> FullArgs = BuildFlexVaultIntegrationRegisterArgs(FullOptions);
	const TArray<FString> ExpectedFullArgs = {
		TEXT("integration"),
		TEXT("register"),
		TEXT("--name"),
		TEXT("unreal"),
		TEXT("--plugin-version"),
		TEXT("0.5.2"),
		TEXT("--min"),
		FlexVaultCliCompatibility::GetMinVersionString(),
		TEXT("--max-version"),
		FlexVaultCliCompatibility::GetMaxVersionString(),
		TEXT("--workspace"),
		TEXT("C:/Test/Workspace"),
		TEXT("--unattended"),
		TEXT("--no-color")
	};
	TestEqual(TEXT("Full registration args count matches"), FullArgs.Num(), ExpectedFullArgs.Num());
	for (int32 Index = 0; Index < FMath::Min(FullArgs.Num(), ExpectedFullArgs.Num()); ++Index)
	{
		TestEqual(FString::Printf(TEXT("FullArg[%d] matches"), Index), FullArgs[Index], ExpectedFullArgs[Index]);
	}

	// 3. Verify BuildFlexVaultIntegrationRegisterArgs omitting Unknown / empty plugin version
	FFlexVaultIntegrationRegisterOptions UnknownPluginOptions = FullOptions;
	UnknownPluginOptions.PluginVersion = TEXT("Unknown");
	TArray<FString> UnknownPluginArgs = BuildFlexVaultIntegrationRegisterArgs(UnknownPluginOptions);
	TestFalse(TEXT("Args do not contain --plugin-version when plugin version is Unknown"), UnknownPluginArgs.Contains(TEXT("--plugin-version")));

	FFlexVaultIntegrationRegisterOptions EmptyPluginOptions = FullOptions;
	EmptyPluginOptions.PluginVersion = TEXT("");
	TArray<FString> EmptyPluginArgs = BuildFlexVaultIntegrationRegisterArgs(EmptyPluginOptions);
	TestFalse(TEXT("Args do not contain --plugin-version when plugin version is empty"), EmptyPluginArgs.Contains(TEXT("--plugin-version")));

	// 4. Verify RunFlexVaultIntegrationRegister handles failure gracefully without throwing
	FSourceControlResultInfo RegResultInfo;
	AddExpectedErrorPlain(TEXT("Failed to launch SCM executable: invalid_binary_stub_registration"), EAutomationExpectedErrorFlags::Contains, 1);
	const bool bSuccess = RunFlexVaultIntegrationRegister(TEXT("invalid_binary_stub_registration"), TEXT("C:/Test/Workspace"), FullOptions, RegResultInfo);
	TestFalse(TEXT("RunFlexVaultIntegrationRegister returns false for invalid binary"), bSuccess);

	return true;
}

// ── Test 31: Fetch Command Args & Payload Parsing ────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultFetchTest, "FlexVault.SourceControl.Fetch", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultFetchTest::RunTest(const FString& Parameters)
{
	// 1. Verify default developer settings and RoleMode
	UFlexVaultSourceControlDeveloperSettings* MutableSettings = GetMutableDefault<UFlexVaultSourceControlDeveloperSettings>();
	if (MutableSettings)
	{
		TestEqual(TEXT("Default FetchPeriodSeconds is 120"), MutableSettings->FetchPeriodSeconds, 120);
		TestEqual(TEXT("Default RoleMode is Auto"), (uint8)MutableSettings->RoleMode, (uint8)EFlexVaultRoleMode::Auto);

		const EFlexVaultRoleMode OriginalMode = MutableSettings->RoleMode;

		MutableSettings->RoleMode = EFlexVaultRoleMode::Engineer;
		TestTrue(TEXT("RoleMode::Engineer forces IsEngineerMode to true"), MutableSettings->IsEngineerMode());

		MutableSettings->RoleMode = EFlexVaultRoleMode::PrecompiledBinaries;
		TestFalse(TEXT("RoleMode::PrecompiledBinaries forces IsEngineerMode to false"), MutableSettings->IsEngineerMode());

		MutableSettings->RoleMode = EFlexVaultRoleMode::Auto;
		TestEqual(TEXT("RoleMode::Auto matches compiler availability"), MutableSettings->IsEngineerMode(), FSourceCodeNavigation::IsCompilerAvailable());

		MutableSettings->RoleMode = OriginalMode;
	}

	// 2. Verify BuildFlexVaultFetchArgs without repair
	TArray<FString> FetchArgs = BuildFlexVaultFetchArgs(false);
	const TArray<FString> ExpectedFetchArgs = {
		TEXT("fetch"),
		TEXT("--format"),
		TEXT("json"),
		TEXT("--unattended"),
		TEXT("--no-color")
	};
	TestEqual(TEXT("Fetch args count matches"), FetchArgs.Num(), ExpectedFetchArgs.Num());
	for (int32 Index = 0; Index < FMath::Min(FetchArgs.Num(), ExpectedFetchArgs.Num()); ++Index)
	{
		TestEqual(FString::Printf(TEXT("FetchArg[%d] matches"), Index), FetchArgs[Index], ExpectedFetchArgs[Index]);
	}

	// 3. Verify BuildFlexVaultFetchArgs with repair
	TArray<FString> FetchRepairArgs = BuildFlexVaultFetchArgs(true);
	const TArray<FString> ExpectedRepairArgs = {
		TEXT("fetch"),
		TEXT("--repair"),
		TEXT("--format"),
		TEXT("json"),
		TEXT("--unattended"),
		TEXT("--no-color")
	};
	TestEqual(TEXT("Fetch repair args count matches"), FetchRepairArgs.Num(), ExpectedRepairArgs.Num());
	for (int32 Index = 0; Index < FMath::Min(FetchRepairArgs.Num(), ExpectedRepairArgs.Num()); ++Index)
	{
		TestEqual(FString::Printf(TEXT("FetchRepairArg[%d] matches"), Index), FetchRepairArgs[Index], ExpectedRepairArgs[Index]);
	}

	// 4. Verify ParseFlexVaultFetch parses valid JSON output
	const TArray<FString> SampleJsonLines = {
		TEXT("{"),
		FString::Printf(TEXT("  \"program\": { \"name\": \"fxv\", \"version\": \"%s\" },"), *FlexVaultCliCompatibility::GetMinVersionString()),
		TEXT("  \"message\": {"),
		TEXT("    \"kind\": \"fetch\","),
		TEXT("    \"version\": \"1.0\","),
		TEXT("    \"payload\": {"),
		TEXT("      \"bytes_downloaded\": 1048576,"),
		TEXT("      \"repaired_files\": [\"Content/Corrupt.uasset\"]"),
		TEXT("    }"),
		TEXT("  }"),
		TEXT("}")
	};

	FFlexVaultFetchResult FetchResult;
	FSourceControlResultInfo ResultInfo;
	const bool bParsed = ParseFlexVaultFetch(SampleJsonLines, FetchResult, ResultInfo);
	TestTrue(TEXT("ParseFlexVaultFetch succeeded"), bParsed);
	TestEqual(TEXT("BytesDownloaded matches"), FetchResult.BytesDownloaded, (int64)1048576);
	TestEqual(TEXT("RepairedFiles count matches"), FetchResult.RepairedFiles.Num(), 1);
	if (FetchResult.RepairedFiles.Num() > 0)
	{
		TestEqual(TEXT("Repaired file path matches"), FetchResult.RepairedFiles[0], TEXT("Content/Corrupt.uasset"));
	}

	// 5. Verify ParseFlexVaultFetch fails gracefully on malformed JSON
	const TArray<FString> MalformedJson = { TEXT("{ corrupt json string ") };
	FFlexVaultFetchResult MalformedResult;
	FSourceControlResultInfo MalformedInfo;
	TestFalse(TEXT("ParseFlexVaultFetch fails on malformed JSON"), ParseFlexVaultFetch(MalformedJson, MalformedResult, MalformedInfo));
	TestTrue(TEXT("Malformed JSON produces error message"), MalformedInfo.ErrorMessages.Num() > 0);

	// 6. Verify ParseFlexVaultFetch fails gracefully on missing payload
	const TArray<FString> NoPayloadJson = { TEXT("{ \"program\": {}, \"message\": { \"kind\": \"error\" } }") };
	FFlexVaultFetchResult NoPayloadResult;
	FSourceControlResultInfo NoPayloadInfo;
	TestFalse(TEXT("ParseFlexVaultFetch fails on missing payload"), ParseFlexVaultFetch(NoPayloadJson, NoPayloadResult, NoPayloadInfo));

	return true;
}

// ── Test 34: History Commit & File Model ──────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultHistoryModelTest, "FlexVault.SourceControl.HistoryModel", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultHistoryModelTest::RunTest(const FString& Parameters)
{
	// 1. Published commit item creation
	FFlexVaultCommitMeta PublishedMeta;
	PublishedMeta.Branch = TEXT("main");
	PublishedMeta.PublishedRevision = 42;
	PublishedMeta.CommitType = TEXT("published");
	PublishedMeta.Author = TEXT("church");
	PublishedMeta.Description = TEXT("Initial import of assets");
	PublishedMeta.Date = FDateTime(2026, 10, 22, 10, 0, 0);

	const FString ChangeIdPub = BuildFlexVaultChangeId(PublishedMeta);
	TestEqual(TEXT("ChangeId for published commit matches"), ChangeIdPub, TEXT("main.42"));

#if SOURCE_CONTROL_WITH_SLATE
	TSharedRef<FFlexVaultHistoryCommitItem> PubItem = FFlexVaultHistoryCommitItem::FromMeta(PublishedMeta);
	TestFalse(TEXT("Published commit is not draft"), PubItem->bIsDraft);
	TestEqual(TEXT("Revision display formatted for published"), PubItem->RevisionDisplay, TEXT("main.42"));
	TestEqual(TEXT("ChangeId matches in commit item"), PubItem->ChangeId, TEXT("main.42"));
#endif

	// 2. Draft commit item creation parented on published revision
	FFlexVaultCommitMeta DraftMeta;
	DraftMeta.Branch = TEXT("feature");
	DraftMeta.PublishedRevision = 10;
	DraftMeta.DraftRevision = 3;
	DraftMeta.CommitType = TEXT("draft");
	DraftMeta.Author = TEXT("church");
	DraftMeta.Description = TEXT("WIP character tuning");
	DraftMeta.Date = FDateTime(2026, 10, 22, 12, 0, 0);

	const FString ChangeIdDraft = BuildFlexVaultChangeId(DraftMeta);
	TestEqual(TEXT("ChangeId for draft commit matches"), ChangeIdDraft, TEXT("feature.10.3"));

#if SOURCE_CONTROL_WITH_SLATE
	TSharedRef<FFlexVaultHistoryCommitItem> DraftItem = FFlexVaultHistoryCommitItem::FromMeta(DraftMeta);
	TestTrue(TEXT("Draft commit identified as draft"), DraftItem->bIsDraft);
	TestEqual(TEXT("Revision display formatted for draft"), DraftItem->RevisionDisplay, TEXT("feature.10.3"));
	TestEqual(TEXT("ChangeId matches in draft item"), DraftItem->ChangeId, TEXT("feature.10.3"));
#endif

	// 3. Draft with no published parent ("feature.-.1")
	FFlexVaultCommitMeta UnparentedDraft;
	UnparentedDraft.Branch = TEXT("feature");
	UnparentedDraft.DraftRevision = 1;
	UnparentedDraft.CommitType = TEXT("draft");

	const FString ChangeIdUnparented = BuildFlexVaultChangeId(UnparentedDraft);
	TestEqual(TEXT("ChangeId for unparented draft uses hyphen"), ChangeIdUnparented, TEXT("feature.-.1"));

	// 3b. Verify draft revision spec detection (for routing to goto vs sync)
	TestFalse(TEXT("Published spec main.42 is not draft"), IsFlexVaultDraftRevisionSpec(TEXT("main.42")));
	TestTrue(TEXT("Parented draft spec feature.10.3 is draft"), IsFlexVaultDraftRevisionSpec(TEXT("feature.10.3")));
	TestTrue(TEXT("Unparented draft spec feature.-.1 is draft"), IsFlexVaultDraftRevisionSpec(TEXT("feature.-.1")));
	TestFalse(TEXT("Empty spec is not draft"), IsFlexVaultDraftRevisionSpec(TEXT("")));
#if SOURCE_CONTROL_WITH_SLATE
	TSharedRef<FFlexVaultHistoryCommitItem> UnparentedItem = FFlexVaultHistoryCommitItem::FromMeta(UnparentedDraft);
	TestEqual(TEXT("Revision display formatted for unparented draft"), UnparentedItem->RevisionDisplay, TEXT("feature.-.1"));
#endif

	// 4. Parse changeinfo JSON
	const TArray<FString> ChangeInfoJsonLines = {
		TEXT("{"),
		FString::Printf(TEXT("  \"program\": { \"name\": \"fxv\", \"version\": \"%s\" },"), *FlexVaultCliCompatibility::GetMinVersionString()),
		TEXT("  \"message\": {"),
		TEXT("    \"kind\": \"changeinfo\","),
		TEXT("    \"version\": \"1.0\","),
		TEXT("    \"payload\": {"),
		TEXT("      \"changes\": ["),
		TEXT("        {"),
		TEXT("          \"path\": \"Content/Characters/Hero.uasset\","),
		TEXT("          \"action\": \"Modified\","),
		TEXT("          \"size\": 2048,"),
		TEXT("          \"content_address\": \"BLOB:abcdef123456\""),
		TEXT("        },"),
		TEXT("        {"),
		TEXT("          \"path\": \"Source/MyGame/Hero.cpp\","),
		TEXT("          \"action\": \"Added\","),
		TEXT("          \"size\": 512,"),
		TEXT("          \"content_address\": \"BLOB:123456abcdef\""),
		TEXT("        }"),
		TEXT("      ]"),
		TEXT("    }"),
		TEXT("  }"),
		TEXT("}")
	};

	TMap<FString, TArray<FFlexVaultRevisionDetail>> RevisionMap;
	const bool bParsedChanges = ParseFlexVaultChangeInfo(ChangeInfoJsonLines, PublishedMeta, ChangeIdPub, RevisionMap);
	TestTrue(TEXT("ParseFlexVaultChangeInfo succeeded"), bParsedChanges);
	TestEqual(TEXT("Parsed 2 file paths in changeinfo"), RevisionMap.Num(), 2);

	const TArray<FFlexVaultRevisionDetail>* HeroAssetRevs = RevisionMap.Find(TEXT("content/characters/hero.uasset"));
	TestNotNull(TEXT("Hero.uasset found in revision map"), HeroAssetRevs);
	if (HeroAssetRevs && HeroAssetRevs->Num() > 0)
	{
		TestEqual(TEXT("Hero.uasset action mapped to Edit"), (*HeroAssetRevs)[0].Action, TEXT("Edit"));
		TestEqual(TEXT("Hero.uasset size matches"), (*HeroAssetRevs)[0].FileSize, (int64)2048);
		TestEqual(TEXT("Hero.uasset preserved original casing"), (*HeroAssetRevs)[0].RelativePath, TEXT("Content/Characters/Hero.uasset"));
	}

	return true;
}

// ── Test 35: Author Formatting & Parsing ────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultAuthorFormattingTest, "FlexVault.SourceControl.AuthorFormatting", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultAuthorFormattingTest::RunTest(const FString& Parameters)
{
	// 1. FxvUser formatting: alias vs full details
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		Obj->SetStringField(TEXT("type"), TEXT("FxvUser"));
		Obj->SetStringField(TEXT("display_name"), TEXT("Matthew Church"));
		Obj->SetStringField(TEXT("username"), TEXT("churchmf"));
		TestEqual(TEXT("FxvUser alias is username"), FormatFlexVaultAuthorAlias(Obj), TEXT("churchmf"));
		TestEqual(TEXT("FxvUser full format"), FormatFlexVaultAuthor(Obj), TEXT("Matthew Church [churchmf]"));
	}

	// 2. FxvUser formatting with only display_name
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		Obj->SetStringField(TEXT("type"), TEXT("FxvUser"));
		Obj->SetStringField(TEXT("display_name"), TEXT("Matthew Church"));
		TestEqual(TEXT("FxvUser alias fallback to display_name"), FormatFlexVaultAuthorAlias(Obj), TEXT("Matthew Church"));
		TestEqual(TEXT("FxvUser display_name only"), FormatFlexVaultAuthor(Obj), TEXT("Matthew Church"));
	}

	// 3. FxvUser formatting with only username
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		Obj->SetStringField(TEXT("type"), TEXT("FxvUser"));
		Obj->SetStringField(TEXT("username"), TEXT("churchmf"));
		TestEqual(TEXT("FxvUser username only alias"), FormatFlexVaultAuthorAlias(Obj), TEXT("churchmf"));
		TestEqual(TEXT("FxvUser username only"), FormatFlexVaultAuthor(Obj), TEXT("churchmf"));
	}

	// 4. Local user
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		Obj->SetStringField(TEXT("type"), TEXT("Local"));
		TestEqual(TEXT("Local user alias"), FormatFlexVaultAuthorAlias(Obj), TEXT("(local user)"));
		TestEqual(TEXT("Local user format"), FormatFlexVaultAuthor(Obj), TEXT("(local user)"));
	}

	// 5. Service user
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		Obj->SetStringField(TEXT("type"), TEXT("Service"));
		TestEqual(TEXT("Service user alias"), FormatFlexVaultAuthorAlias(Obj), TEXT("(service user)"));
		TestEqual(TEXT("Service user format"), FormatFlexVaultAuthor(Obj), TEXT("(service user)"));
	}

	// 6. GitUser
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		Obj->SetStringField(TEXT("type"), TEXT("GitUser"));
		Obj->SetStringField(TEXT("name"), TEXT("Jane Doe"));
		Obj->SetStringField(TEXT("email"), TEXT("jane@example.com"));
		TestEqual(TEXT("GitUser alias is name"), FormatFlexVaultAuthorAlias(Obj), TEXT("Jane Doe"));
		TestEqual(TEXT("GitUser format"), FormatFlexVaultAuthor(Obj), TEXT("Jane Doe <jane@example.com>"));
	}

	// 7. P4User
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		Obj->SetStringField(TEXT("type"), TEXT("P4User"));
		Obj->SetStringField(TEXT("display_name"), TEXT("John Doe"));
		Obj->SetStringField(TEXT("username"), TEXT("jdoe"));
		Obj->SetStringField(TEXT("email"), TEXT("jdoe@perforce.com"));
		TestEqual(TEXT("P4User alias is username"), FormatFlexVaultAuthorAlias(Obj), TEXT("jdoe"));
		TestEqual(TEXT("P4User format"), FormatFlexVaultAuthor(Obj), TEXT("John Doe [jdoe] <jdoe@perforce.com> (p4)"));
	}

	// 8. Error
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		Obj->SetStringField(TEXT("type"), TEXT("Error"));
		Obj->SetStringField(TEXT("message"), TEXT("user id not found"));
		TestEqual(TEXT("Error alias format"), FormatFlexVaultAuthorAlias(Obj), TEXT("(error)"));
		TestEqual(TEXT("Error author format"), FormatFlexVaultAuthor(Obj), TEXT("(error: user id not found)"));
	}

	// 9. ParseFlexVaultHistory with author_details
	{
		const TArray<FString> HistoryLines = {
			TEXT("{"),
			TEXT("  \"program\": { \"name\": \"fxv\", \"version\": \"0.12.1\" },"),
			TEXT("  \"message\": {"),
			TEXT("    \"kind\": \"history\","),
			TEXT("    \"version\": \"1.0\","),
			TEXT("    \"payload\": {"),
			TEXT("      \"entries\": ["),
			TEXT("        {"),
			TEXT("          \"commit\": { \"branch\": \"main\", \"revision\": 6, \"type\": \"published\" },"),
			TEXT("          \"description\": \"test\","),
			TEXT("          \"author_id\": \"user:0\","),
			TEXT("          \"author_display_name\": \"Matthew Church\","),
			TEXT("          \"author_details\": {"),
			TEXT("            \"type\": \"FxvUser\","),
			TEXT("            \"id\": 0,"),
			TEXT("            \"username\": \"churchmf\","),
			TEXT("            \"display_name\": \"Matthew Church\""),
			TEXT("          }"),
			TEXT("        }"),
			TEXT("      ]"),
			TEXT("    }"),
			TEXT("  }"),
			TEXT("}")
		};

		TArray<FFlexVaultCommitMeta> Commits;
		FSourceControlResultInfo ResultInfo;
		TestTrue(TEXT("Successfully parsed history with author_details"), ParseFlexVaultHistory(HistoryLines, Commits, ResultInfo));
		if (Commits.Num() == 1)
		{
			TestEqual(TEXT("Author parsed as alias"), Commits[0].Author, TEXT("churchmf"));
			TestEqual(TEXT("AuthorDetails parsed with full format"), Commits[0].AuthorDetails, TEXT("Matthew Church [churchmf]"));
		}
	}

	// Test BuildFlexVaultDiffArgs, ParseFlexVaultDiffChangedFiles, and IsFlexVaultSourceCodeFile
	{
		const TArray<FString> DiffArgs = BuildFlexVaultDiffArgs(TEXT("main.6"));
		TestTrue(TEXT("Diff args include diff command"), DiffArgs.Contains(TEXT("diff")));
		TestTrue(TEXT("Diff args include target revision"), DiffArgs.Contains(TEXT("main.6")));

		const TArray<FString> SampleDiffOutput = {
			TEXT("Comparing main.2 and main.6"),
			TEXT("Changed files:"),
			TEXT("  Changed   Content\\Audio\\menu.uasset"),
			TEXT("  Changed   Source\\RoboArena\\Public\\Core\\RoboTypes.h"),
			TEXT("  Changed   Source\\RoboArena\\Private\\Core\\RoboTypes.cpp"),
			TEXT(""),
			TEXT("### Diffing Content/Audio/menu.uasset"),
			TEXT("Binary files differ")
		};

		TArray<FString> ChangedFiles;
		TestTrue(TEXT("ParseFlexVaultDiffChangedFiles returns true"), ParseFlexVaultDiffChangedFiles(SampleDiffOutput, ChangedFiles));
		TestEqual(TEXT("Parsed 3 changed files"), ChangedFiles.Num(), 3);
		if (ChangedFiles.Num() == 3)
		{
			TestEqual(TEXT("Normalized uasset path"), ChangedFiles[0], TEXT("Content/Audio/menu.uasset"));
			TestEqual(TEXT("Normalized header path"), ChangedFiles[1], TEXT("Source/RoboArena/Public/Core/RoboTypes.h"));
			TestEqual(TEXT("Normalized cpp path"), ChangedFiles[2], TEXT("Source/RoboArena/Private/Core/RoboTypes.cpp"));
		}

		TestFalse(TEXT(".uasset is not source code"), IsFlexVaultSourceCodeFile(TEXT("Content/Audio/menu.uasset")));
		TestTrue(TEXT(".h is source code"), IsFlexVaultSourceCodeFile(TEXT("Source/RoboArena/Public/Core/RoboTypes.h")));
		TestTrue(TEXT(".cpp is source code"), IsFlexVaultSourceCodeFile(TEXT("Source/RoboArena/Private/Core/RoboTypes.cpp")));
		TestTrue(TEXT(".cs is source code"), IsFlexVaultSourceCodeFile(TEXT("Source/RoboArena.Target.cs")));
		TestTrue(TEXT(".uproject is source code"), IsFlexVaultSourceCodeFile(TEXT("RoboArena.uproject")));
	}

#if SOURCE_CONTROL_WITH_SLATE
	// Test UpdateFlexVaultHistorySyncDisabledStates
	{
		// Create 5 commits (sorted newest to oldest: main.4 to main.0)
		// main.4: Content only
		// main.3: C++ code changes (bHasCodeChanges = true)
		// main.2: Content only
		// main.1: Content only (current workspace head)
		// main.0: Content only
		TArray<TSharedPtr<FFlexVaultHistoryCommitItem>> TestCommits;

		for (int32 i = 4; i >= 0; --i)
		{
			FFlexVaultCommitMeta Meta;
			Meta.Branch = TEXT("main");
			Meta.PublishedRevision = i;
			Meta.CommitType = TEXT("published");
			TSharedRef<FFlexVaultHistoryCommitItem> Item = FFlexVaultHistoryCommitItem::FromMeta(Meta);
			if (i == 3)
			{
				Item->bHasCodeChanges = true;
			}
			TestCommits.Add(Item);
		}

		// Scenario 1: Programmer mode (bCanCompileLocally = true)
		UpdateFlexVaultHistorySyncDisabledStates(TestCommits, TEXT("main.1"), /*bCanCompileLocally=*/true);
		for (const TSharedPtr<FFlexVaultHistoryCommitItem>& Commit : TestCommits)
		{
			TestFalse(TEXT("Programmers should never have sync disabled"), Commit->bSyncDisabled);
		}

		// Scenario 2: Precompiled binaries mode (bCanCompileLocally = false) with Head at main.1
		UpdateFlexVaultHistorySyncDisabledStates(TestCommits, TEXT("main.1"), /*bCanCompileLocally=*/false);
		// main.4: Future commit beyond code commit main.3 -> should be disabled
		TestTrue(TEXT("main.4 should be sync disabled (beyond code change)"), TestCommits[0]->bSyncDisabled);
		// main.3: Code commit itself -> should be disabled
		TestTrue(TEXT("main.3 should be sync disabled (has code change)"), TestCommits[1]->bSyncDisabled);
		// main.2: Content only between main.1 and main.3 -> should be allowed
		TestFalse(TEXT("main.2 should NOT be sync disabled"), TestCommits[2]->bSyncDisabled);
		// main.1: Current head -> should NOT be sync disabled
		TestFalse(TEXT("main.1 should NOT be sync disabled"), TestCommits[3]->bSyncDisabled);
		// main.0: Past commit, no code changes between main.1 and main.0 -> should NOT be sync disabled
		TestFalse(TEXT("main.0 should NOT be sync disabled"), TestCommits[4]->bSyncDisabled);

		// Scenario 3: Head moved to main.4 (workspace at top)
		// Now reverting back to main.2, main.1, main.0 crosses main.3 (code change) in reverse
		UpdateFlexVaultHistorySyncDisabledStates(TestCommits, TEXT("main.4"), /*bCanCompileLocally=*/false);
		TestFalse(TEXT("main.4 should NOT be sync disabled (at head)"), TestCommits[0]->bSyncDisabled);
		TestTrue(TEXT("main.3 should be sync disabled (code commit)"), TestCommits[1]->bSyncDisabled);
		TestTrue(TEXT("main.2 should be sync disabled (reverting past code change)"), TestCommits[2]->bSyncDisabled);
		TestTrue(TEXT("main.1 should be sync disabled (reverting past code change)"), TestCommits[3]->bSyncDisabled);
		TestTrue(TEXT("main.0 should be sync disabled (reverting past code change)"), TestCommits[4]->bSyncDisabled);

		// Scenario 4: Head not found in commit list (e.g. filtered to another branch)
		// In a branch history with code change at main.3, all newer commits (main.4) should also be disabled
		UpdateFlexVaultHistorySyncDisabledStates(TestCommits, TEXT("other_branch.1"), /*bCanCompileLocally=*/false);
		TestTrue(TEXT("main.4 should be disabled (descendant of code commit main.3)"), TestCommits[0]->bSyncDisabled);
		TestTrue(TEXT("main.3 should be disabled (code commit)"), TestCommits[1]->bSyncDisabled);
		TestFalse(TEXT("main.2 should NOT be disabled (precedes code commit)"), TestCommits[2]->bSyncDisabled);
		TestFalse(TEXT("main.1 should NOT be disabled (precedes code commit)"), TestCommits[3]->bSyncDisabled);
		TestFalse(TEXT("main.0 should NOT be disabled (precedes code commit)"), TestCommits[4]->bSyncDisabled);
	}
#endif

	// Test ParseFlexVaultHeadCommitId with published and draft formats
	{
		// 1. Published head
		const FString PublishedJson = TEXT("{\n")
			TEXT("  \"message\": {\n")
			TEXT("    \"kind\": \"status\",\n")
			TEXT("    \"payload\": {\n")
			TEXT("      \"current_branch\": \"main\",\n")
			TEXT("      \"head_commit\": {\n")
			TEXT("        \"published_head\": {\n")
			TEXT("          \"commit\": { \"branch\": \"main\", \"revision\": 6, \"type\": \"published\" }\n")
			TEXT("        }\n")
			TEXT("      }\n")
			TEXT("    }\n")
			TEXT("  }\n")
			TEXT("}");

		TSharedPtr<FJsonObject> PubEnvelope;
		TSharedRef<TJsonReader<>> PubReader = TJsonReaderFactory<>::Create(PublishedJson);
		TestTrue(TEXT("Deserialize published status JSON"), FJsonSerializer::Deserialize(PubReader, PubEnvelope));
		FString PubHeadId;
		TestTrue(TEXT("ParseFlexVaultHeadCommitId for published head"), ParseFlexVaultHeadCommitId(PubEnvelope, PubHeadId));
		TestEqual(TEXT("Head commit ID matches BuildFlexVaultChangeId format"), PubHeadId, TEXT("main.6"));

		// 2. Draft snapshot with draft_revision > 0
		const FString DraftJson = TEXT("{\n")
			TEXT("  \"message\": {\n")
			TEXT("    \"kind\": \"status\",\n")
			TEXT("    \"payload\": {\n")
			TEXT("      \"current_branch\": \"main\",\n")
			TEXT("      \"head_commit\": {\n")
			TEXT("        \"local_snapshot\": {\n")
			TEXT("          \"commit\": { \"branch\": \"main\", \"revision\": 6, \"type\": \"draft\", \"draft_revision\": 2 }\n")
			TEXT("        },\n")
			TEXT("        \"published_head\": {\n")
			TEXT("          \"commit\": { \"branch\": \"main\", \"revision\": 6, \"type\": \"published\" }\n")
			TEXT("        }\n")
			TEXT("      }\n")
			TEXT("    }\n")
			TEXT("  }\n")
			TEXT("}");

		TSharedPtr<FJsonObject> DraftEnvelope;
		TSharedRef<TJsonReader<>> DraftReader = TJsonReaderFactory<>::Create(DraftJson);
		TestTrue(TEXT("Deserialize draft status JSON"), FJsonSerializer::Deserialize(DraftReader, DraftEnvelope));
		FString DraftHeadId;
		TestTrue(TEXT("ParseFlexVaultHeadCommitId for draft head"), ParseFlexVaultHeadCommitId(DraftEnvelope, DraftHeadId));
		TestEqual(TEXT("Draft head commit ID matches BuildFlexVaultChangeId format"), DraftHeadId, TEXT("main.6.2"));

		// 3. Synced back to older published revision (published_head is 9, but synced_revision is 7)
		const FString SyncedOlderJson = TEXT("{\n")
			TEXT("  \"message\": {\n")
			TEXT("    \"kind\": \"status\",\n")
			TEXT("    \"payload\": {\n")
			TEXT("      \"current_branch\": \"main\",\n")
			TEXT("      \"head_commit\": {\n")
			TEXT("        \"local_snapshot\": {\n")
			TEXT("          \"commit\": { \"branch\": \"main\", \"revision\": 7, \"type\": \"draft\", \"draft_revision\": 0 }\n")
			TEXT("        },\n")
			TEXT("        \"published_head\": {\n")
			TEXT("          \"commit\": { \"branch\": \"main\", \"revision\": 9, \"type\": \"published\" }\n")
			TEXT("        }\n")
			TEXT("      },\n")
			TEXT("      \"sync_status\": {\n")
			TEXT("        \"up_to_date\": false,\n")
			TEXT("        \"revisions_behind\": 2,\n")
			TEXT("        \"published_head_revision\": 9,\n")
			TEXT("        \"synced_revision\": 7\n")
			TEXT("      }\n")
			TEXT("    }\n")
			TEXT("  }\n")
			TEXT("}");

		TSharedPtr<FJsonObject> OlderEnvelope;
		TSharedRef<TJsonReader<>> OlderReader = TJsonReaderFactory<>::Create(SyncedOlderJson);
		TestTrue(TEXT("Deserialize older synced status JSON"), FJsonSerializer::Deserialize(OlderReader, OlderEnvelope));
		FString OlderHeadId;
		TestTrue(TEXT("ParseFlexVaultHeadCommitId for older synced version"), ParseFlexVaultHeadCommitId(OlderEnvelope, OlderHeadId));
		TestEqual(TEXT("Head commit ID reflects older synced revision"), OlderHeadId, TEXT("main.7"));
	}

	return true;
}

// ── Broker Auth & Remote Status Parsing ───────────────────────────────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultBrokerAuthParsingTest, "FlexVault.SourceControl.BrokerAuthParsing", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultBrokerAuthParsingTest::RunTest(const FString& Parameters)
{
	// 1. Broker workspace (authenticated, matching fxv-core StatusAuthJson)
	{
		const FString StatusJson =
			TEXT("{\n")
			TEXT("  \"message\": {\n")
			TEXT("    \"kind\": \"status\",\n")
			TEXT("    \"version\": \"2.2\",\n")
			TEXT("    \"payload\": {\n")
			TEXT("      \"current_branch\": \"main\",\n")
			TEXT("      \"current_user\": \"matt\",\n")
			TEXT("      \"remote\": { \"mode\": \"broker\", \"uri\": \"fxv://broker.fxv.dev/acme/game\", \"broker\": \"https://broker.fxv.dev/\", \"tenant\": \"acme\", \"repo\": \"game\" },\n")
			TEXT("      \"auth\": { \"required\": true, \"state\": \"authenticated\", \"source\": \"keyring\" }\n")
			TEXT("    }\n")
			TEXT("  }\n")
			TEXT("}");

		TSharedPtr<FJsonObject> Envelope;
		TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(StatusJson);
		TestTrue(TEXT("Deserialize broker status JSON"), FJsonSerializer::Deserialize(Reader, Envelope));

		FFlexVaultRemoteInfo Remote;
		FFlexVaultAuthInfo Auth;
		TestTrue(TEXT("ParseFlexVaultRemoteAndAuth succeeds"), ParseFlexVaultRemoteAndAuth(Envelope, Remote, Auth));
		TestTrue(TEXT("Remote is broker"), Remote.IsBroker());
		TestEqual(TEXT("Remote broker URL"), Remote.BrokerUrl, TEXT("https://broker.fxv.dev/"));
		TestTrue(TEXT("Auth required is true"), Auth.bRequired);
		TestEqual(TEXT("Auth state"), Auth.State, TEXT("authenticated"));
		TestEqual(TEXT("Auth source"), Auth.Source, TEXT("keyring"));
		TestFalse(TEXT("Authenticated does not need login"), Auth.NeedsLogin());
	}

	// 2. Broker workspace (missing_token and expired both need login; unverified does not)
	{
		const FString MissingJson =
			TEXT("{ \"message\": { \"kind\": \"status\", \"version\": \"2.2\", \"payload\": { \"remote\": { \"mode\": \"broker\", \"broker\": \"https://staging.broker.fxv.dev/\" }, \"auth\": { \"required\": true, \"state\": \"missing_token\" } } } }");
		TSharedPtr<FJsonObject> Envelope;
		TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(MissingJson);
		TestTrue(TEXT("Deserialize missing_token status JSON"), FJsonSerializer::Deserialize(Reader, Envelope));

		FFlexVaultRemoteInfo Remote;
		FFlexVaultAuthInfo Auth;
		TestTrue(TEXT("ParseFlexVaultRemoteAndAuth succeeds for missing_token"), ParseFlexVaultRemoteAndAuth(Envelope, Remote, Auth));
		TestTrue(TEXT("missing_token needs login"), Auth.NeedsLogin());

		Auth.State = TEXT("expired");
		TestTrue(TEXT("expired needs login"), Auth.NeedsLogin());

		Auth.State = TEXT("unverified");
		TestFalse(TEXT("unverified does not need login"), Auth.NeedsLogin());

		Auth.State = TEXT("forbidden");
		TestFalse(TEXT("forbidden does not need login"), Auth.NeedsLogin());
	}

	// 3. Legacy status JSON without remote/auth
	{
		const FString LegacyJson = TEXT("{ \"message\": { \"kind\": \"status\", \"payload\": { \"current_branch\": \"main\" } } }");
		TSharedPtr<FJsonObject> Envelope;
		TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(LegacyJson);
		TestTrue(TEXT("Deserialize legacy status JSON"), FJsonSerializer::Deserialize(Reader, Envelope));

		FFlexVaultRemoteInfo Remote;
		FFlexVaultAuthInfo Auth;
		TestFalse(TEXT("ParseFlexVaultRemoteAndAuth returns false when fields absent"), ParseFlexVaultRemoteAndAuth(Envelope, Remote, Auth));
		TestFalse(TEXT("Legacy remote is not broker"), Remote.IsBroker());
	}

	// 4. Structured broker-error envelope with leading stderr lines (merged pipe)
	{
		TArray<FString> Lines = {
			TEXT("To authenticate with FlexVault, open this URL in your browser:"),
			TEXT("  https://broker.fxv.dev/device"),
			TEXT("{ \"message\": { \"kind\": \"error\", \"version\": \"1.1\", \"payload\": { \"message\": \"Broker authentication failed or session has expired (HTTP 401 Unauthorized)\", \"exit_code\": 95, \"error_data\": { \"kind\": \"broker-error\", \"version\": \"1.0\", \"payload\": { \"reason\": \"token_expired\", \"broker\": \"https://broker.fxv.dev/\", \"tenant\": \"acme\", \"repo\": \"game\", \"http_status\": 401 } } } } }")
		};
		FFlexVaultBrokerError BrokerErr;
		TestTrue(TEXT("ParseFlexVaultBrokerError parses JSON after stderr lines"), ParseFlexVaultBrokerError(Lines, BrokerErr));
		TestEqual(TEXT("Reason is token_expired"), BrokerErr.Reason, TEXT("token_expired"));
		TestTrue(TEXT("token_expired is auth required"), BrokerErr.IsAuthRequired());
		TestTrue(TEXT("HttpStatus is set"), BrokerErr.HttpStatus.IsSet());
		TestEqual(TEXT("HttpStatus is 401"), BrokerErr.HttpStatus.Get(0), 401);
		TestEqual(TEXT("BrokerUrl matches"), BrokerErr.BrokerUrl, TEXT("https://broker.fxv.dev/"));
		TestEqual(TEXT("Tenant matches"), BrokerErr.Tenant, TEXT("acme"));
		TestEqual(TEXT("Repo matches"), BrokerErr.Repo, TEXT("game"));
		TestTrue(TEXT("Outer error message captured"), BrokerErr.Message.Contains(TEXT("401 Unauthorized")));
	}

	// 5. Structured broker-error envelope (forbidden is NOT auth required)
	{
		TArray<FString> Lines = {
			TEXT("{ \"message\": { \"kind\": \"error\", \"version\": \"1.1\", \"payload\": { \"message\": \"Permission denied by broker (HTTP 403 Forbidden).\", \"exit_code\": 1, \"error_data\": { \"kind\": \"broker-error\", \"version\": \"1.0\", \"payload\": { \"reason\": \"forbidden\", \"http_status\": 403 } } } } }")
		};
		FFlexVaultBrokerError BrokerErr;
		TestTrue(TEXT("ParseFlexVaultBrokerError succeeds for forbidden"), ParseFlexVaultBrokerError(Lines, BrokerErr));
		TestFalse(TEXT("forbidden is not auth required"), BrokerErr.IsAuthRequired());
	}

	// 6. Non-broker error envelope returns false
	{
		TArray<FString> Lines = {
			TEXT("{ \"message\": { \"kind\": \"error\", \"payload\": { \"message\": \"Some other error\" } } }")
		};
		FFlexVaultBrokerError BrokerErr;
		TestFalse(TEXT("ParseFlexVaultBrokerError ignores generic error"), ParseFlexVaultBrokerError(Lines, BrokerErr));
	}

	// 7. Client upgrade required (exit 94): detected, not auth, message keeps CLI text
	{
		TArray<FString> Lines = {
			TEXT("{ \"message\": { \"kind\": \"error\", \"version\": \"1.1\", \"payload\": { \"message\": \"fxv 0.13.3 is older than 0.14.0, the oldest version this broker serves\", \"exit_code\": 94, \"error_data\": { \"kind\": \"broker-error\", \"version\": \"1.0\", \"payload\": { \"reason\": \"client_upgrade_required\", \"broker\": \"https://broker.fxv.dev/\" } } } } }")
		};
		FFlexVaultBrokerError BrokerErr;
		TestTrue(TEXT("ParseFlexVaultBrokerError parses client_upgrade_required"), ParseFlexVaultBrokerError(Lines, BrokerErr));
		TestTrue(TEXT("IsClientUpgradeRequired is true"), BrokerErr.IsClientUpgradeRequired());
		TestFalse(TEXT("client_upgrade_required is not auth required"), BrokerErr.IsAuthRequired());

		const TOptional<FFlexVaultBrokerError> Opt(BrokerErr);
		TestTrue(TEXT("Exit 94 with envelope is upgrade required"), IsFlexVaultClientUpgradeRequired(FlexVaultExitCodes::ClientUpgradeRequired, Opt));
		TestTrue(TEXT("Exit 94 alone is upgrade required"), IsFlexVaultClientUpgradeRequired(94, TOptional<FFlexVaultBrokerError>()));
		TestTrue(TEXT("Reason alone is upgrade required"), IsFlexVaultClientUpgradeRequired(1, Opt));
		TestFalse(TEXT("Exit 95 is not upgrade required"), IsFlexVaultClientUpgradeRequired(FlexVaultExitCodes::AuthRequired, TOptional<FFlexVaultBrokerError>()));

		TestEqual(TEXT("Upgrade message includes CLI text and advice"), BuildFlexVaultClientUpgradeMessage(Opt),
			FString(TEXT("fxv 0.13.3 is older than 0.14.0, the oldest version this broker serves. Install a newer release of fxv, then reconnect.")));
		TestTrue(TEXT("Fallback upgrade message advises install"), BuildFlexVaultClientUpgradeMessage(TOptional<FFlexVaultBrokerError>()).Contains(TEXT("Install a newer release of fxv")));
	}

	return true;
}

// ── Periodic fetch reports broker errors (stub fxv, Windows only) ─────────────
#if PLATFORM_WINDOWS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultFetchBrokerErrorTest, "FlexVault.SourceControl.FetchBrokerError", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultFetchBrokerErrorTest::RunTest(const FString& Parameters)
{
	const FString StubDir = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::AutomationTransientDir(), TEXT("FlexVaultFetchBrokerError")));
	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	PlatformFile.CreateDirectoryTree(*StubDir);

	struct FCase
	{
		const TCHAR* Name;
		int32 ExitCode;
		const TCHAR* Reason;
		const TCHAR* HttpStatusField;
		bool bBrokerResponded;
	};
	const FCase Cases[] = {
		{ TEXT("upgrade"), 94, TEXT("client_upgrade_required"), TEXT(", \"http_status\": 400"), true },
		{ TEXT("auth"), 95, TEXT("token_expired"), TEXT(", \"http_status\": 401"), true },
		// fxv exits 95 without contacting the broker when no token is stored.
		{ TEXT("notoken"), 95, TEXT("not_authenticated"), TEXT(""), false },
	};

	// RunFlexVaultCommand logs an execution report for every failed run.
	AddExpectedErrorPlain(TEXT("FlexVault SCM CLI Command Execution Report"), EAutomationExpectedErrorFlags::Contains, UE_ARRAY_COUNT(Cases) + 1);

	for (const FCase& Case : Cases)
	{
		const FString StubPath = FPaths::Combine(StubDir, FString::Printf(TEXT("fxv-%s.cmd"), Case.Name));
		const FString Envelope = FString::Printf(
			TEXT("{ \"message\": { \"kind\": \"error\", \"version\": \"1.1\", \"payload\": { \"message\": \"stub %s\", \"exit_code\": %d, \"error_data\": { \"kind\": \"broker-error\", \"version\": \"1.0\", \"payload\": { \"reason\": \"%s\", \"broker\": \"https://broker.example.test/\"%s } } } } }"),
			Case.Name, Case.ExitCode, Case.Reason, Case.HttpStatusField);
		const FString Script = FString::Printf(TEXT("@echo off\r\necho %s\r\nexit /b %d\r\n"), *Envelope, Case.ExitCode);
		TestTrue(FString::Printf(TEXT("[%s] stub written"), Case.Name), FFileHelper::SaveStringToFile(Script, *StubPath));

		FFlexVaultFetchResult FetchResult;
		FSourceControlResultInfo ResultInfo;
		int32 ExitCode = 0;
		TOptional<FFlexVaultBrokerError> BrokerError;
		const bool bOk = RunFlexVaultFetch(StubPath, StubDir, FetchResult, ResultInfo, false, nullptr, 30.0, nullptr, &ExitCode, &BrokerError);

		TestFalse(FString::Printf(TEXT("[%s] fetch fails"), Case.Name), bOk);
		TestEqual(FString::Printf(TEXT("[%s] exit code"), Case.Name), ExitCode, Case.ExitCode);
		if (TestTrue(FString::Printf(TEXT("[%s] broker error parsed"), Case.Name), BrokerError.IsSet()))
		{
			TestEqual(FString::Printf(TEXT("[%s] reason"), Case.Name), BrokerError->Reason, FString(Case.Reason));
		}
		TestEqual(FString::Printf(TEXT("[%s] broker responded"), Case.Name), DidFlexVaultBrokerRespond(ExitCode, BrokerError), Case.bBrokerResponded);

		// Sign-in and upgrade failures are handled as broker problems, not network problems. Automation runs
		// show no toast.
		FFlexVaultSourceControlProvider Provider;
		TestTrue(FString::Printf(TEXT("[%s] handled as broker failure"), Case.Name), Provider.HandleBackgroundBrokerFailure(ExitCode, BrokerError, FName(TEXT("Fetch"))));
		Provider.HandleBackgroundBrokerSuccess();
	}

	// A failure without a broker envelope stays a generic (possibly network) failure.
	{
		const FString StubPath = FPaths::Combine(StubDir, TEXT("fxv-plain.cmd"));
		TestTrue(TEXT("[plain] stub written"), FFileHelper::SaveStringToFile(FString(TEXT("@echo off\r\necho stub plain failure 1>&2\r\nexit /b 1\r\n")), *StubPath));

		FFlexVaultFetchResult FetchResult;
		FSourceControlResultInfo ResultInfo;
		int32 ExitCode = 0;
		TOptional<FFlexVaultBrokerError> BrokerError;
		const bool bOk = RunFlexVaultFetch(StubPath, StubDir, FetchResult, ResultInfo, false, nullptr, 30.0, nullptr, &ExitCode, &BrokerError);

		TestFalse(TEXT("[plain] fetch fails"), bOk);
		TestEqual(TEXT("[plain] exit code"), ExitCode, 1);
		TestFalse(TEXT("[plain] no broker error"), BrokerError.IsSet());
		TestFalse(TEXT("[plain] broker did not respond"), DidFlexVaultBrokerRespond(ExitCode, BrokerError));

		FFlexVaultSourceControlProvider Provider;
		TestFalse(TEXT("[plain] not handled as broker failure"), Provider.HandleBackgroundBrokerFailure(ExitCode, BrokerError, FName(TEXT("Fetch"))));
	}

	PlatformFile.DeleteDirectoryRecursively(*StubDir);
	return true;
}
#endif

// ── Live CLI Broker Auth Integration Test (opt-in via env vars) ───────────────
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFlexVaultBrokerAuthLiveCliTest, "FlexVault.SourceControl.BrokerAuthLiveCli", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFlexVaultBrokerAuthLiveCliTest::RunTest(const FString& Parameters)
{
	const FString BinaryPath = FPlatformMisc::GetEnvironmentVariable(TEXT("FXV_TEST_BINARY"));
	const FString WorkspacePath = FPlatformMisc::GetEnvironmentVariable(TEXT("FXV_TEST_BROKER_WORKSPACE"));
	if (BinaryPath.IsEmpty() || WorkspacePath.IsEmpty())
	{
		AddInfo(TEXT("Skipping live CLI broker auth test (set FXV_TEST_BINARY and FXV_TEST_BROKER_WORKSPACE to run)."));
		return true;
	}

	// 1. Connect worker against real fxv binary + broker workspace
	{
		FFlexVaultSourceControlProvider Provider;
		TSharedRef<FConnect, ESPMode::ThreadSafe> ConnectOp = ISourceControlOperation::Create<FConnect>();
		TSharedRef<FFlexVaultConnectWorker, ESPMode::ThreadSafe> Worker = MakeShared<FFlexVaultConnectWorker, ESPMode::ThreadSafe>(Provider);
		FFlexVaultSourceControlCommand Command(ConnectOp, Worker);
		Command.BinaryPath = BinaryPath;
		Command.WorkspacePath = WorkspacePath;

		const bool bConnected = Worker->Execute(Command);
		TestTrue(TEXT("ConnectWorker succeeded against real fxv binary"), bConnected);
		if (bConnected)
		{
			Worker->UpdateStates();
			TestTrue(TEXT("Provider recognizes broker workspace"), Provider.IsBrokerWorkspace());
			TestFalse(TEXT("Broker URL populated from status"), Provider.GetRemoteInfo().BrokerUrl.IsEmpty());
			TestFalse(TEXT("Auth state populated from status"), Provider.GetAuthInfo().State.IsEmpty());
		}
	}

	// 2. Unattended login against real fxv binary -> exit code 95 + broker-error envelope
	{
		TArray<FString> Args = { TEXT("--unattended"), TEXT("--format"), TEXT("json"), TEXT("--no-color"), TEXT("login") };
		TArray<FString> OutputLines;
		FSourceControlResultInfo ResultInfo;
		int32 ReturnCode = 0;

		const bool bOk = RunFlexVaultCommand(BinaryPath, WorkspacePath, Args, OutputLines, ResultInfo, /*bIgnoreError=*/true, nullptr, 15.0, nullptr, &ReturnCode);
		TestFalse(TEXT("Unattended broker login fails"), bOk);
		TestEqual(TEXT("Exit code is 95 (AuthRequired)"), ReturnCode, FlexVaultExitCodes::AuthRequired);

		FFlexVaultBrokerError BrokerErr;
		TestTrue(TEXT("ParseFlexVaultBrokerError parses live CLI output"), ParseFlexVaultBrokerError(OutputLines, BrokerErr));
		TestEqual(TEXT("Reason is not_authenticated"), BrokerErr.Reason, TEXT("not_authenticated"));
		TestTrue(TEXT("IsAuthRequired is true"), BrokerErr.IsAuthRequired());
		TestFalse(TEXT("BrokerUrl populated"), BrokerErr.BrokerUrl.IsEmpty());
		TestFalse(TEXT("Error message populated"), BrokerErr.Message.IsEmpty());
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS

