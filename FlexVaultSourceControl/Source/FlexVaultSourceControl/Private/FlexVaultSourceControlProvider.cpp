// Copyright (c) 2025-2026 FlexVault Inc. All Rights Reserved.

#include "FlexVaultSourceControlProvider.h"
#include "FlexVaultSourceControlDeveloperSettings.h"
#include "FlexVaultSourceControlCommand.h"
#include "FlexVaultAutoSnapshot.h"
#include "FlexVaultIgnoreChecker.h"
#include "Workers/FlexVaultConnectWorker.h"
#include "Workers/FlexVaultUpdateStatusWorker.h"
#include "Workers/FlexVaultCheckOutWorker.h"
#include "Workers/FlexVaultCheckInWorker.h"
#include "Workers/FlexVaultMarkForAddWorker.h"
#include "Workers/FlexVaultDeleteWorker.h"
#include "Workers/FlexVaultCopyWorker.h"
#include "Workers/FlexVaultRevertWorker.h"
#include "Workers/FlexVaultResolveWorker.h"
#include "Workers/FlexVaultSyncWorker.h"
#include "Workers/FlexVaultGetSourceControlRevisionInfoWorker.h"
#include "Workers/FlexVaultSourceControlWorkerHelper.h"
#include "SourceControlOperations.h"
#include "SourceControlHelpers.h"
#include "ISourceControlModule.h"
#include "ScopedSourceControlProgress.h"
#include "Misc/QueuedThreadPool.h"
#include "Misc/ScopeRWLock.h"
#include "Misc/Paths.h"
#include "Misc/App.h"
#include "Async/Async.h"
#include "Logging/MessageLog.h"
#include "HAL/PlatformApplicationMisc.h"
#include "UObject/GarbageCollection.h"
#include "UObject/UObjectGlobals.h"

#if SOURCE_CONTROL_WITH_SLATE
#include "Widgets/SNullWidget.h"
#include "Framework/Notifications/NotificationManager.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Framework/Application/SlateApplication.h"
#include "SFlexVaultLoginDialog.h"
#include "SFlexVaultSettingsWidget.h"
#include "Interfaces/IMainFrameModule.h"
#endif


#define LOCTEXT_NAMESPACE "FlexVaultSourceControl"

DEFINE_LOG_CATEGORY(LogFlexVault);

namespace FlexVaultSourceControlConstants
{
	const FName Connect(TEXT("Connect"));
	const FName UpdateStatus(TEXT("UpdateStatus"));
	const FName CheckOut(TEXT("CheckOut"));
	const FName CheckIn(TEXT("CheckIn"));
	const FName MarkForAdd(TEXT("MarkForAdd"));
	const FName Delete(TEXT("Delete"));
	const FName Copy(TEXT("Copy"));
	const FName Revert(TEXT("Revert"));
	const FName Resolve(TEXT("Resolve"));
	const FName Sync(TEXT("Sync"));
	const FName GetSourceControlRevisionInfo(TEXT("GetSourceControlRevisionInfo"));
}

static FName ProviderName("FlexVault");

FFlexVaultSourceControlProvider::FFlexVaultSourceControlProvider()
	: OwnerName(TEXT("Default"))
	, bIsEnabled(false)
	, bServerAvailable(false)
	, bStatusUpdateDelayed(false)
{
}

void FFlexVaultSourceControlProvider::Init(bool bForceConnection)
{
	bIsEnabled = true;
	const EInitFlags Flags = bForceConnection ? EInitFlags::AttemptConnection : EInitFlags::None;
	Init(Flags);
}

ISourceControlProvider::FInitResult FFlexVaultSourceControlProvider::Init(EInitFlags Flags)
{
	bIsEnabled = true;
	FInitResult Result;

	if ((Flags & EInitFlags::AttemptConnection) != EInitFlags::None)
	{
		// Test connection via Connect worker execution (synchronously)
		TSharedRef<FConnect, ESPMode::ThreadSafe> ConnectOp = ISourceControlOperation::Create<FConnect>();
		TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe> Worker = CreateWorker(ConnectOp->GetName());
		if (Worker.IsValid())
		{
			// NOTE: We must allocate the command on the heap to avoid access violations. This mirrors the standard 
			// Git and Perforce source control provider implementations. FlexVault's Tick() routine 
			// processes completions and deletes commands asynchronously on the Game Thread via AsyncTask. 
			// Future Refactoring: Consider enforcing heap-only allocation by protecting the constructor 
			// and exposing a static factory method, or modernizing the pipeline to use UE::Tasks.
			TUniquePtr<FFlexVaultSourceControlCommand> Command = MakeUnique<FFlexVaultSourceControlCommand>(ConnectOp, Worker.ToSharedRef());
			Command->Concurrency = EConcurrency::Synchronous;
			
			ECommandResult::Type CmdResult = IssueCommand(MoveTemp(Command), true);

			if (!bServerAvailable)
			{
				Result.Errors.ErrorMessage = ConnectOp->GetErrorText();
				Result.Errors.AdditionalErrors = ConnectOp->GetResultInfo().ErrorMessages;
				if (LastConnectionError.IsEmpty())
				{
					LastConnectionError = ConnectOp->GetErrorText();
				}
			}
		}
	}

	Result.bIsAvailable = bServerAvailable;
	return Result;
}

FFlexVaultSourceControlProvider::~FFlexVaultSourceControlProvider()
{
	UnregisterMainFrameCreated();
}

void FFlexVaultSourceControlProvider::Close()
{
	FWriteScopeLock WriteLock(StateCacheLock);
	StateCache.Empty();
	bIsEnabled = false;
	bServerAvailable = false;
	CurrentBranch.Empty();
	CurrentUser.Empty();
	RemoteInfo = FFlexVaultRemoteInfo();
	AuthInfo = FFlexVaultAuthInfo();
	bBackgroundSignInPrompted = false;
	bBackgroundAuthRefused = false;
	bBackgroundUpgradeRequired = false;
	UnregisterMainFrameCreated();
	LastConnectionError = FText::GetEmpty();
	LastRemoteError = FText::GetEmpty();
	PendingStatusUpdates.Empty();
	bStatusUpdateDelayed = false;
#if SOURCE_CONTROL_WITH_SLATE
	ActiveAuthNotification.Reset();
	ActiveRemoteErrorNotification.Reset();
	bClientUpgradeNotified = false;
#endif
}

namespace
{
	FString FormatBrokerAuthStateForDisplay(const FString& State)
	{
		if (State.Equals(TEXT("authenticated"), ESearchCase::IgnoreCase))
		{
			return TEXT("Signed in");
		}
		if (State.Equals(TEXT("missing_token"), ESearchCase::IgnoreCase))
		{
			return TEXT("Sign-in required");
		}
		if (State.Equals(TEXT("expired"), ESearchCase::IgnoreCase))
		{
			return TEXT("Session expired");
		}
		if (State.Equals(TEXT("forbidden"), ESearchCase::IgnoreCase))
		{
			return TEXT("Access denied");
		}
		if (State.Equals(TEXT("offline"), ESearchCase::IgnoreCase))
		{
			return TEXT("Offline (broker unreachable)");
		}
		if (State.Equals(TEXT("unverified"), ESearchCase::IgnoreCase))
		{
			return TEXT("Unverified (local cache)");
		}
		return !State.IsEmpty() ? State : TEXT("Unknown");
	}

	FText SummarizeErrorForToast(const FText& FullError, const TOptional<FFlexVaultBrokerError>& BrokerError = TOptional<FFlexVaultBrokerError>())
	{
		if (BrokerError.IsSet() && BrokerError->IsNetworkUnreachable())
		{
			return LOCTEXT("FlexVaultRemoteUnreachableSummary", "Could not reach the remote repository. Check your network connection or VPN, then try again.");
		}

		FString Msg = FullError.ToString().TrimStartAndEnd();
		if (Msg.IsEmpty())
		{
			return LOCTEXT("FlexVaultGenericErrorSummary", "Operation failed. See the Source Control log for details.");
		}

		if (Msg.Contains(TEXT("Failed to reach broker"), ESearchCase::IgnoreCase) ||
			Msg.Contains(TEXT("network_unreachable"), ESearchCase::IgnoreCase) ||
			Msg.Contains(TEXT("Reqwest error"), ESearchCase::IgnoreCase) ||
			Msg.Contains(TEXT("error sending request"), ESearchCase::IgnoreCase) ||
			Msg.Contains(TEXT("Could not read the FXV repository"), ESearchCase::IgnoreCase))
		{
			return LOCTEXT("FlexVaultRemoteUnreachableSummary", "Could not reach the remote repository. Check your network connection or VPN, then try again.");
		}

		// Strip to first line and cap length so toasts and tooltips stay readable; full details go to Message Log.
		int32 NewlineIdx = INDEX_NONE;
		if (Msg.FindChar(TEXT('\n'), NewlineIdx))
		{
			Msg = Msg.Left(NewlineIdx).TrimEnd();
		}
		constexpr int32 MaxToastLen = 140;
		if (Msg.Len() > MaxToastLen)
		{
			Msg = Msg.Left(MaxToastLen).TrimEnd() + TEXT("...");
		}
		return FText::FromString(Msg);
	}
}

void FFlexVaultSourceControlProvider::ApplyBrokerLoginSuccess(const FString& InUsername, const FString& InEmail)
{
	if (!InUsername.IsEmpty())
	{
		SetCurrentUser(InUsername);
	}
	AuthInfo.State = TEXT("authenticated");
	bBackgroundSignInPrompted = false;
	bBackgroundAuthRefused = false;
	if (!InEmail.IsEmpty())
	{
		AuthInfo.Identity = InEmail;
	}
	OutputStateChangedEvent();
}

void FFlexVaultSourceControlProvider::SetRemoteUnreachableError(const FText& InError)
{
	const bool bWasReachable = LastRemoteError.IsEmpty();
	LastRemoteError = SummarizeErrorForToast(InError);

#if SOURCE_CONTROL_WITH_SLATE
	if (bWasReachable && !LastRemoteError.IsEmpty() && !IsRunningCommandlet())
	{
		if (!ActiveRemoteErrorNotification.IsValid())
		{
			FNotificationInfo Info(LOCTEXT("FlexVaultRemoteUnreachableTitle", "FlexVault: Remote repository unreachable"));
			Info.SubText = LastRemoteError;
			Info.bFireAndForget = true;
			Info.FadeOutDuration = 1.0f;
			Info.ExpireDuration = 8.0f;
			Info.bUseThrobber = false;
			Info.bUseSuccessFailIcons = true;

			TSharedPtr<SNotificationItem> Notification = FSlateNotificationManager::Get().AddNotification(Info);
			if (Notification.IsValid())
			{
				Notification->SetCompletionState(SNotificationItem::CS_Fail);
				ActiveRemoteErrorNotification = Notification;
			}
		}
	}
#endif
}

void FFlexVaultSourceControlProvider::ClearRemoteUnreachableError()
{
	LastRemoteError = FText::GetEmpty();
#if SOURCE_CONTROL_WITH_SLATE
	if (TSharedPtr<SNotificationItem> Existing = ActiveRemoteErrorNotification.Pin())
	{
		Existing->Fadeout();
	}
	ActiveRemoteErrorNotification.Reset();
#endif
}

FText FFlexVaultSourceControlProvider::GetStatusText() const
{
	if (!bServerAvailable)
	{
		if (!LastConnectionError.IsEmpty())
		{
			FFormatNamedArguments DisconnectArgs;
			DisconnectArgs.Add(TEXT("Status"), LOCTEXT("Disconnected", "Disconnected"));
			DisconnectArgs.Add(TEXT("Reason"), LastConnectionError);

			return FText::Format(
				LOCTEXT("StatusTextDisconnectedWithReason", "FlexVault Source Control: {Status}\nReason: {Reason}"),
				DisconnectArgs
			);
		}

		return FText::Format(
			LOCTEXT("StatusTextDisconnected", "FlexVault Source Control: {0}"),
			LOCTEXT("Disconnected", "Disconnected")
		);
	}

	FText UserDisplay;
	if (!CurrentUser.IsEmpty())
	{
		UserDisplay = FText::FromString(CurrentUser);
	}
	else
	{
		UserDisplay = LOCTEXT("UserLoggedOutWarning", "logged out (login required before check-in)");
	}

	FFormatNamedArguments Args;
	Args.Add(TEXT("Status"), LOCTEXT("Connected", "Connected"));
	Args.Add(TEXT("Branch"), FText::FromString(!CurrentBranch.IsEmpty() ? CurrentBranch : TEXT("-")));
	Args.Add(TEXT("User"), UserDisplay);

	TArray<FText> Lines;
	Lines.Add(FText::Format(
		LOCTEXT("StatusTextConnectedWithBranch", "FlexVault Source Control: {Status}\nBranch: {Branch}\nUser: {User}"),
		Args
	));

	if (IsBrokerWorkspace())
	{
		FString AuthDisplay = FormatBrokerAuthStateForDisplay(AuthInfo.State);
		if (!AuthInfo.Identity.IsEmpty())
		{
			AuthDisplay = FString::Printf(TEXT("%s (%s)"), *AuthDisplay, *AuthInfo.Identity);
		}
		Lines.Add(FText::Format(LOCTEXT("StatusTextBrokerAuthLine", "Broker Auth: {0}"), FText::FromString(AuthDisplay)));

		// Status doesn't contact the broker, so a refusal seen by the periodic fetch is shown separately.
		if (bBackgroundUpgradeRequired)
		{
			Lines.Add(LOCTEXT("StatusTextBrokerUpgradeRequired", "Broker: fxv upgrade required (the broker refused this fxv)"));
		}
		else if (bBackgroundAuthRefused)
		{
			Lines.Add(LOCTEXT("StatusTextBrokerSignInRequired", "Broker: sign-in required (the broker refused the last fetch)"));
		}
	}

	if (!LastRemoteError.IsEmpty())
	{
		Lines.Add(FText::Format(LOCTEXT("StatusTextRemoteUnreachableLine", "Remote: Unreachable ({0})"), LastRemoteError));
	}

	return FText::Join(FText::FromString(TEXT("\n")), Lines);
}

TMap<ISourceControlProvider::EStatus, FString> FFlexVaultSourceControlProvider::GetStatus() const
{
	TMap<EStatus, FString> Result;
	Result.Add(EStatus::Enabled, IsEnabled() ? TEXT("Yes") : TEXT("No"));
	Result.Add(EStatus::Connected, (IsEnabled() && IsAvailable()) ? TEXT("Yes") : TEXT("No"));
	Result.Add(EStatus::Repository, FindFlexVaultWorkspaceRoot());
	if (!CurrentBranch.IsEmpty())
	{
		Result.Add(EStatus::Branch, CurrentBranch);
	}
	if (!CurrentUser.IsEmpty())
	{
		Result.Add(EStatus::User, CurrentUser);
	}
	return Result;
}

bool FFlexVaultSourceControlProvider::IsEnabled() const
{
	return bIsEnabled;
}

bool FFlexVaultSourceControlProvider::IsAvailable() const
{
	return bServerAvailable;
}

const FName& FFlexVaultSourceControlProvider::GetName() const
{
	return ProviderName;
}

ECommandResult::Type FFlexVaultSourceControlProvider::GetState(const TArray<FString>& InFiles, TArray<FSourceControlStateRef>& OutState, EStateCacheUsage::Type InStateCacheUsage)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FFlexVaultSourceControlProvider::GetState);

	if (InFiles.Num() == 0)
	{
		return ECommandResult::Failed;
	}

	for (const FString& File : InFiles)
	{
		TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> State = GetStateInternal(File);
		OutState.Add(State);

		if (InStateCacheUsage == EStateCacheUsage::ForceUpdate || State->IsUnknown())
		{
			PendingStatusUpdates.Add(File);
		}
	}

	if (PendingStatusUpdates.Num() > 0 && !bStatusUpdateDelayed)
	{
		bStatusUpdateDelayed = true;
	}

	return ECommandResult::Succeeded;
}

TArray<FSourceControlStateRef> FFlexVaultSourceControlProvider::GetCachedStateByPredicate(TFunctionRef<bool(const FSourceControlStateRef&)> Predicate) const
{
	TArray<FSourceControlStateRef> OutState;
	FReadScopeLock ReadLock(StateCacheLock);
	for (const auto& CacheEntry : StateCache)
	{
		if (Predicate(CacheEntry.Value))
		{
			OutState.Add(CacheEntry.Value);
		}
	}
	return OutState;
}

FDelegateHandle FFlexVaultSourceControlProvider::RegisterSourceControlStateChanged_Handle(const FSourceControlStateChanged::FDelegate& SourceControlStateChanged)
{
	return OnSourceControlStateChanged.Add(SourceControlStateChanged);
}

void FFlexVaultSourceControlProvider::UnregisterSourceControlStateChanged_Handle(FDelegateHandle Handle)
{
	OnSourceControlStateChanged.Remove(Handle);
}

ECommandResult::Type FFlexVaultSourceControlProvider::Execute(
	const FSourceControlOperationRef& InOperation,
	FSourceControlChangelistPtr InChangelist,
	const TArray<FString>& InFiles,
	EConcurrency::Type InConcurrency,
	const FSourceControlOperationComplete& InOperationCompleteDelegate
)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FFlexVaultSourceControlProvider::Execute);

	if (FFlexVaultAutoSnapshot::IsFetchInFlight())
	{
		FFlexVaultAutoSnapshot::CancelFetch();
	}

	if (!IsEnabled() && InOperation->GetName() != FlexVaultSourceControlConstants::Connect)
	{
		InOperationCompleteDelegate.ExecuteIfBound(InOperation, ECommandResult::Failed);
		return ECommandResult::Failed;
	}

	if (InOperation->GetName() == FlexVaultSourceControlConstants::CheckIn)
	{
		if (!EnsureUserLoggedInBeforeCheckIn())
		{
			InOperationCompleteDelegate.ExecuteIfBound(InOperation, ECommandResult::Cancelled);
			return ECommandResult::Cancelled;
		}
	}

	TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe> Worker = CreateWorker(InOperation->GetName());
	if (!Worker.IsValid())
	{
		InOperationCompleteDelegate.ExecuteIfBound(InOperation, ECommandResult::Failed);
		return ECommandResult::Failed;
	}

	// Create command instance
	TUniquePtr<FFlexVaultSourceControlCommand> Command = MakeUnique<FFlexVaultSourceControlCommand>(
		InOperation,
		Worker.ToSharedRef(),
		InOperationCompleteDelegate
	);

	Command->Files = InFiles;
	Command->Concurrency = InConcurrency;

	return IssueCommand(MoveTemp(Command), InConcurrency == EConcurrency::Synchronous);
}

bool FFlexVaultSourceControlProvider::CanExecuteOperation(const FSourceControlOperationRef& InOperation) const
{
	FName OpName = InOperation->GetName();
	return OpName == FlexVaultSourceControlConstants::Connect ||
		   OpName == FlexVaultSourceControlConstants::UpdateStatus ||
		   OpName == FlexVaultSourceControlConstants::CheckOut ||
		   OpName == FlexVaultSourceControlConstants::CheckIn ||
		   OpName == FlexVaultSourceControlConstants::MarkForAdd ||
		   OpName == FlexVaultSourceControlConstants::Delete ||
		   OpName == FlexVaultSourceControlConstants::Copy ||
		   OpName == FlexVaultSourceControlConstants::Revert ||
		   OpName == FlexVaultSourceControlConstants::Resolve ||
		   OpName == FlexVaultSourceControlConstants::Sync ||
		   OpName == FlexVaultSourceControlConstants::GetSourceControlRevisionInfo;
}

bool FFlexVaultSourceControlProvider::HasOperationInFlight(const FName& InOperationName) const
{
	for (const FFlexVaultSourceControlCommand* Command : CommandQueue)
	{
		if (Command->Operation->GetName() == InOperationName)
		{
			return true;
		}
	}
	return false;
}

void FFlexVaultSourceControlProvider::Tick()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FFlexVaultSourceControlProvider::Tick);

	// Defer execution of SCM command to the next game thread tick to accumulate and batch requests.
	// While disconnected the batch is kept, since status would fail the same way Connect did; it runs
	// after the next successful Connect.
	if (bStatusUpdateDelayed && PendingStatusUpdates.Num() > 0 && bServerAvailable)
	{
		bStatusUpdateDelayed = false;
		TArray<FString> FilesToUpdate = PendingStatusUpdates.Array();
		PendingStatusUpdates.Empty();

		// De-duplicate in-flight status requests globally to avoid spawning redundant background status updates
		bool bAlreadyInFlight = false;
		for (const FFlexVaultSourceControlCommand* Command : CommandQueue)
		{
			if (Command->Operation->GetName() == FlexVaultSourceControlConstants::UpdateStatus)
			{
				bAlreadyInFlight = true;
				break;
			}
		}

		if (!bAlreadyInFlight)
		{
			Execute(ISourceControlOperation::Create<FUpdateStatus>(), nullptr, FilesToUpdate, EConcurrency::Asynchronous);
		}
	}

	// Guard against returning results or updating states while Engine Initial Load, Garbage Collection, or Async Package Loading is in progress.
	// Executing callbacks or notifying object reloads during GC/Async Loading/Initial Load can cause memory corruption or crashes.
	if (GIsInitialLoad || IsGarbageCollecting() || IsAsyncLoading())
	{
		return;
	}

	for (int32 Index = 0; Index < CommandQueue.Num(); ++Index)
	{
		FFlexVaultSourceControlCommand* Command = CommandQueue[Index];
		if (Command->bExecuteProcessed.Load())
		{
			UE_LOG(LogFlexVault, Verbose, TEXT("FlexVault SCM: Tick - found completed command: %s, Concurrency=%d"), *Command->Operation->GetName().ToString(), (int32)Command->Concurrency);
			
			CommandQueue.RemoveAt(Index);
			--Index;

			HandleCommandNotifications(*Command);

			// If Connect operation, update provider connection state before returning results
			const bool bIsConnect = (Command->Operation->GetName() == FlexVaultSourceControlConstants::Connect);
			if (bIsConnect)
			{
				OnConnectOperationComplete(Command->bCommandSuccessful && !Command->IsCanceled());
			}

			// Execute ReturnResults inline to match Git and Perforce design
			Command->ReturnResults();

			if (Command->Concurrency == EConcurrency::Asynchronous)
			{
				delete Command;
			}
			
			// Process only one command per tick loop (similar to Git SCM) to prevent concurrent modification issues
			break;
		}
	}
}

#if SOURCE_CONTROL_WITH_SLATE
TSharedRef<class SWidget> FFlexVaultSourceControlProvider::MakeSettingsWidget() const
{
	return SNew(SFlexVaultSettingsWidget);
}
#endif

TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> FFlexVaultSourceControlProvider::GetStateInternal(const FString& InFilename)
{
	FString NormalizedFilename = InFilename;
	NormalizedFilename.ReplaceInline(TEXT("\\"), TEXT("/"));

	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe>* State;
	{
		FReadScopeLock ReadLock(StateCacheLock);
		State = StateCache.Find(NormalizedFilename);
	}

	if (State != nullptr)
	{
		return *State;
	}

	FWriteScopeLock WriteLock(StateCacheLock);
	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> NewState = MakeShared<FFlexVaultSourceControlState>(NormalizedFilename);
	StateCache.Add(NormalizedFilename, NewState);
	return NewState;
}

bool FFlexVaultSourceControlProvider::RemoveFileFromCache(const FString& Filename)
{
	FString NormalizedFilename = Filename;
	NormalizedFilename.ReplaceInline(TEXT("\\"), TEXT("/"));

	FWriteScopeLock WriteLock(StateCacheLock);
	return StateCache.Remove(NormalizedFilename) > 0;
}

void FFlexVaultSourceControlProvider::InvalidateStateCache()
{
	FWriteScopeLock WriteLock(StateCacheLock);
	StateCache.Empty();
}

TUniquePtr<ISourceControlProvider> FFlexVaultSourceControlProvider::Create(const FStringView& InOwnerName, const FSourceControlInitSettings& InInitialSettings) const
{
	TUniquePtr<FFlexVaultSourceControlProvider> Provider = MakeUnique<FFlexVaultSourceControlProvider>();
	Provider->OwnerName = InOwnerName;
	// UE 5.8: explicit Release() required, as implicit covariant TUniquePtr<Derived>->TUniquePtr<Base> move was tightened.
	return TUniquePtr<ISourceControlProvider>(Provider.Release());
}

TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe> FFlexVaultSourceControlProvider::CreateWorker(const FName& InOperationName)
{
	// UE 5.8: MakeShared<T>(*this) fails MSVC template deduction via UE_REWRITE-annotated Forward when
	// the argument is an lvalue reference. Use explicit TSharedPtr construction from raw pointer instead.
	if (InOperationName == FlexVaultSourceControlConstants::Connect)
	{
		return TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe>(new FFlexVaultConnectWorker(*this));
	}
	else if (InOperationName == FlexVaultSourceControlConstants::UpdateStatus)
	{
		return TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe>(new FFlexVaultUpdateStatusWorker(*this));
	}
	else if (InOperationName == FlexVaultSourceControlConstants::CheckOut)
	{
		return TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe>(new FFlexVaultCheckOutWorker(*this));
	}
	else if (InOperationName == FlexVaultSourceControlConstants::CheckIn)
	{
		return TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe>(new FFlexVaultCheckInWorker(*this));
	}
	else if (InOperationName == FlexVaultSourceControlConstants::MarkForAdd)
	{
		return TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe>(new FFlexVaultMarkForAddWorker(*this));
	}
	else if (InOperationName == FlexVaultSourceControlConstants::Delete)
	{
		return TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe>(new FFlexVaultDeleteWorker(*this));
	}
	else if (InOperationName == FlexVaultSourceControlConstants::Copy)
	{
		return TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe>(new FFlexVaultCopyWorker(*this));
	}
	else if (InOperationName == FlexVaultSourceControlConstants::Revert)
	{
		return TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe>(new FFlexVaultRevertWorker(*this));
	}
	else if (InOperationName == FlexVaultSourceControlConstants::Resolve)
	{
		return TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe>(new FFlexVaultResolveWorker(*this));
	}
	else if (InOperationName == FlexVaultSourceControlConstants::Sync)
	{
		return TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe>(new FFlexVaultSyncWorker(*this));
	}
	else if (InOperationName == FlexVaultSourceControlConstants::GetSourceControlRevisionInfo)
	{
		return TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe>(new FFlexVaultGetSourceControlRevisionInfoWorker(*this));
	}

	return nullptr;
}

void FFlexVaultSourceControlProvider::OnConnectOperationComplete(bool bSuccess)
{
	const bool bPreviousServerAvailable = bServerAvailable;
	bServerAvailable = bSuccess;

	if (bServerAvailable)
	{
		LastConnectionError = FText::GetEmpty();
		static bool bHasCheckedIgnoresThisSession = false;
		if (!bHasCheckedIgnoresThisSession)
		{
			bHasCheckedIgnoresThisSession = true;
			FFlexVaultIgnoreChecker::EnsureDefaultIgnores(FindFlexVaultWorkspaceRoot());
		}
	}

	if (bServerAvailable != bPreviousServerAvailable)
	{
		OutputStateChangedEvent();
	}
}

#if SOURCE_CONTROL_WITH_SLATE
namespace
{
	void SetupErrorNotificationDefaults(FNotificationInfo& InInfo)
	{
		InInfo.bFireAndForget = false;
		InInfo.FadeInDuration = 0.2f;
		InInfo.FadeOutDuration = 0.5f;
		InInfo.bUseSuccessFailIcons = true;
		InInfo.WidthOverride = 520.0f;
	}

	void AddStandardErrorNotificationButtons(FNotificationInfo& InInfo, const TSharedRef<TSharedPtr<SNotificationItem>>& InNotificationHandle)
	{
		InInfo.ButtonDetails.Add(FNotificationButtonInfo(
			LOCTEXT("FlexVaultOpenMessageLog", "Open Message Log"),
			FText(),
			FSimpleDelegate::CreateLambda([InNotificationHandle]()
			{
				FMessageLog("SourceControl").Open(EMessageSeverity::Error, true);
				if (InNotificationHandle->IsValid())
				{
					(*InNotificationHandle)->ExpireAndFadeout();
				}
			}),
			SNotificationItem::CS_Fail));

		InInfo.ButtonDetails.Add(FNotificationButtonInfo(
			LOCTEXT("FlexVaultDismiss", "Dismiss"),
			FText(),
			FSimpleDelegate::CreateLambda([InNotificationHandle]()
			{
				if (InNotificationHandle->IsValid())
				{
					(*InNotificationHandle)->ExpireAndFadeout();
				}
			}),
			SNotificationItem::CS_Fail));
	}
}
#endif

namespace
{
	void GetFlexVaultCommandPaths(FString& OutBinaryPath, FString& OutWorkspacePath)
	{
		OutBinaryPath = TEXT("fxv");
		OutWorkspacePath = FindFlexVaultWorkspaceRoot();
		if (UObjectInitialized())
		{
			if (const UFlexVaultSourceControlDeveloperSettings* Settings = GetDefault<UFlexVaultSourceControlDeveloperSettings>())
			{
				OutBinaryPath = Settings->GetEffectiveBinaryPath();
			}
		}
	}
}

void FFlexVaultSourceControlProvider::SetAuthInfo(const FFlexVaultAuthInfo& InAuthInfo)
{
	const bool bNeededLogin = AuthInfo.NeedsLogin();
	AuthInfo = InAuthInfo;

	// Signing in outside the editor (e.g. `fxv login` in a terminal) shows up here as a status
	// refresh. Allow the next expiry to prompt again.
	if (bNeededLogin && !AuthInfo.NeedsLogin())
	{
		bBackgroundSignInPrompted = false;
	}

	// Connect and status succeed with an expired or missing broker session, so nothing else would
	// prompt until a check-in or sync failed. Prompt once as soon as the bad session is reported.
	if (AuthInfo.NeedsLogin() && IsBrokerWorkspace())
	{
		PromptBackgroundSignIn(TOptional<FFlexVaultBrokerError>(), NAME_None);
	}
}

void FFlexVaultSourceControlProvider::PromptBackgroundSignIn(const TOptional<FFlexVaultBrokerError>& InBrokerError, const FName& InOperationName)
{
	if (bBackgroundSignInPrompted || IsRunningCommandlet() || FApp::IsUnattended() || GIsAutomationTesting)
	{
		return;
	}

#if SOURCE_CONTROL_WITH_SLATE
	if (!FSlateApplication::IsInitialized())
	{
		return;
	}

	// Editor startup connects before the main window exists, where a toast is easy to miss. Wait for it.
	IMainFrameModule& MainFrame = FModuleManager::LoadModuleChecked<IMainFrameModule>(TEXT("MainFrame"));
	if (!MainFrame.IsWindowInitialized())
	{
		if (!MainFrameCreatedHandle.IsValid())
		{
			MainFrameCreatedHandle = MainFrame.OnMainFrameCreationFinished().AddRaw(this, &FFlexVaultSourceControlProvider::OnMainFrameCreated);
		}
		return;
	}

	bBackgroundSignInPrompted = true;
	FString BinaryPath;
	FString WorkspacePath;
	GetFlexVaultCommandPaths(BinaryPath, WorkspacePath);
	NotifyBrokerSignInRequired(InBrokerError, InOperationName, BinaryPath, WorkspacePath, /*bOpenMessageLog=*/false);
#endif
}

void FFlexVaultSourceControlProvider::OnMainFrameCreated(TSharedPtr<SWindow> InRootWindow, bool bIsRunningStartupDialog)
{
	UnregisterMainFrameCreated();
	if (bIsEnabled && AuthInfo.NeedsLogin() && IsBrokerWorkspace())
	{
		PromptBackgroundSignIn(TOptional<FFlexVaultBrokerError>(), NAME_None);
	}
}

void FFlexVaultSourceControlProvider::UnregisterMainFrameCreated()
{
#if SOURCE_CONTROL_WITH_SLATE
	if (MainFrameCreatedHandle.IsValid())
	{
		if (IMainFrameModule* MainFrame = FModuleManager::GetModulePtr<IMainFrameModule>(TEXT("MainFrame")))
		{
			MainFrame->OnMainFrameCreationFinished().Remove(MainFrameCreatedHandle);
		}
		MainFrameCreatedHandle.Reset();
	}
#endif
}

bool FFlexVaultSourceControlProvider::HandleBackgroundBrokerFailure(int32 InExitCode, const TOptional<FFlexVaultBrokerError>& InBrokerError, const FName& InOperationName)
{
	if (IsFlexVaultClientUpgradeRequired(InExitCode, InBrokerError))
	{
		bBackgroundUpgradeRequired = true;
#if SOURCE_CONTROL_WITH_SLATE
		if (!bClientUpgradeNotified && !IsRunningCommandlet() && !FApp::IsUnattended() && !GIsAutomationTesting)
		{
			NotifyClientUpgradeRequired(InBrokerError, InOperationName);
		}
#endif
		return true;
	}

	if (InExitCode == FlexVaultExitCodes::AuthRequired || (InBrokerError.IsSet() && InBrokerError->IsAuthRequired()))
	{
		bBackgroundAuthRefused = true;
		PromptBackgroundSignIn(InBrokerError, InOperationName);
		return true;
	}

	return false;
}

void FFlexVaultSourceControlProvider::HandleBackgroundBrokerSuccess()
{
	bBackgroundAuthRefused = false;
	bBackgroundUpgradeRequired = false;
	bBackgroundSignInPrompted = false;
}

void FFlexVaultSourceControlProvider::NotifyClientUpgradeRequired(const TOptional<FFlexVaultBrokerError>& InBrokerError, const FName& InOperationName)
{
#if SOURCE_CONTROL_WITH_SLATE
	const FString UpgradeMessage = BuildFlexVaultClientUpgradeMessage(InBrokerError);
	FMessageLog SourceControlLog("SourceControl");
	SourceControlLog.Error(FText::Format(LOCTEXT("FlexVaultClientUpgradeLogEntry", "FlexVault SCM {0} failed: {1}"), FText::FromName(InOperationName), FText::FromString(UpgradeMessage)));

	// The toast is shown once per connection. Later failures only add their log entry.
	if (bClientUpgradeNotified)
	{
		return;
	}
	bClientUpgradeNotified = true;

	if (!IsRunningCommandlet())
	{
		FNotificationInfo Info(LOCTEXT("FlexVaultClientUpgradeRequiredTitle", "FlexVault: fxv upgrade required."));
		Info.SubText = FText::FromString(UpgradeMessage);
		SetupErrorNotificationDefaults(Info);
		TSharedRef<TSharedPtr<SNotificationItem>> NotificationHandle = MakeShared<TSharedPtr<SNotificationItem>>();
		AddStandardErrorNotificationButtons(Info, NotificationHandle);
		*NotificationHandle = FSlateNotificationManager::Get().AddNotification(Info);
		if (NotificationHandle->IsValid())
		{
			(*NotificationHandle)->SetCompletionState(SNotificationItem::CS_Fail);
		}
	}
#endif
}

void FFlexVaultSourceControlProvider::NotifyBrokerSignInRequired(const TOptional<FFlexVaultBrokerError>& InBrokerError, const FName& InOperationName, const FString& InBinaryPath, const FString& InWorkspacePath, bool bOpenMessageLog)
{
#if SOURCE_CONTROL_WITH_SLATE
	const FString BrokerUrl = (InBrokerError.IsSet() && !InBrokerError->BrokerUrl.IsEmpty())
		? InBrokerError->BrokerUrl
		: RemoteInfo.BrokerUrl;

	FString SubTextStr;
	if (InBrokerError.IsSet() && !InBrokerError->Message.IsEmpty())
	{
		SubTextStr = InBrokerError->Message;
	}
	else
	{
		SubTextStr = TEXT("Your FlexVault broker session is missing or expired. Sign in to continue.");
	}

	FMessageLog SourceControlLog("SourceControl");
	if (InOperationName.IsNone())
	{
		SourceControlLog.Warning(FText::Format(LOCTEXT("FlexVaultBrokerAuthStatusLogEntry", "FlexVault SCM: {0}"), FText::FromString(SubTextStr)));
	}
	else
	{
		SourceControlLog.Error(FText::Format(LOCTEXT("FlexVaultBrokerAuthLogEntry", "FlexVault SCM {0} failed: {1}"), FText::FromName(InOperationName), FText::FromString(SubTextStr)));
	}

	if (IsRunningCommandlet())
	{
		return;
	}

	// One sign-in toast at a time. Each failure still gets its log entry above.
	if (ActiveAuthNotification.IsValid())
	{
		if (bOpenMessageLog)
		{
			SourceControlLog.Open(EMessageSeverity::Error, true);
		}
		return;
	}

	FNotificationInfo Info(LOCTEXT("FlexVaultBrokerAuthRequiredTitle", "FlexVault: Broker sign-in required."));
	Info.SubText = FText::FromString(SubTextStr);
	SetupErrorNotificationDefaults(Info);

	TSharedRef<TSharedPtr<SNotificationItem>> NotificationHandle = MakeShared<TSharedPtr<SNotificationItem>>();
	const FString BinaryPath = InBinaryPath;
	const FString WorkspacePath = InWorkspacePath;

	Info.ButtonDetails.Add(FNotificationButtonInfo(
		LOCTEXT("FlexVaultBrokerSignInButton", "Sign In..."),
		FText(),
		FSimpleDelegate::CreateLambda([NotificationHandle, BinaryPath, WorkspacePath, BrokerUrl]()
		{
			FString LoggedInUser;
			FString LoggedInEmail;
			if (SFlexVaultLoginDialog::ShowModal(BinaryPath, WorkspacePath, LoggedInUser, /*bInIsBrokerWorkspace=*/true, BrokerUrl, &LoggedInEmail))
			{
				if (ISourceControlModule::Get().IsEnabled())
				{
					ISourceControlProvider& ActiveProvider = ISourceControlModule::Get().GetProvider();
					if (ActiveProvider.GetName() == TEXT("FlexVault"))
					{
						FFlexVaultSourceControlProvider& FxvProvider = static_cast<FFlexVaultSourceControlProvider&>(ActiveProvider);
						FxvProvider.ApplyBrokerLoginSuccess(LoggedInUser, LoggedInEmail);
					}
				}

				if (NotificationHandle->IsValid())
				{
					(*NotificationHandle)->SetText(LOCTEXT("FlexVaultBrokerSignedInNotification", "Signed in to FlexVault Broker."));
					(*NotificationHandle)->SetSubText(LOCTEXT("FlexVaultBrokerSignedInSub", "You can now retry your operation."));
					(*NotificationHandle)->SetCompletionState(SNotificationItem::CS_Success);
					(*NotificationHandle)->SetExpireDuration(3.0f);
					(*NotificationHandle)->ExpireAndFadeout();
				}
			}
		}),
		SNotificationItem::CS_Fail));

	Info.ButtonDetails.Add(FNotificationButtonInfo(
		LOCTEXT("FlexVaultCopyBrokerLoginCommand", "Copy 'fxv login'"),
		FText(),
		FSimpleDelegate::CreateLambda([NotificationHandle]()
		{
			FPlatformApplicationMisc::ClipboardCopy(TEXT("fxv login"));
			if (NotificationHandle->IsValid())
			{
				(*NotificationHandle)->SetText(LOCTEXT("FlexVaultCopiedBrokerLogin", "Copied 'fxv login' to clipboard."));
				(*NotificationHandle)->SetSubText(LOCTEXT("FlexVaultCopiedBrokerLoginSub", "Run it in a terminal to sign in via your browser."));
				(*NotificationHandle)->SetCompletionState(SNotificationItem::CS_Success);
				(*NotificationHandle)->SetExpireDuration(3.0f);
				(*NotificationHandle)->ExpireAndFadeout();
			}
		}),
		SNotificationItem::CS_Fail));

	AddStandardErrorNotificationButtons(Info, NotificationHandle);

	*NotificationHandle = FSlateNotificationManager::Get().AddNotification(Info);
	ActiveAuthNotification = *NotificationHandle;
	if (NotificationHandle->IsValid())
	{
		(*NotificationHandle)->SetCompletionState(SNotificationItem::CS_Fail);
	}

	if (bOpenMessageLog)
	{
		SourceControlLog.Open(EMessageSeverity::Error, true);
	}
#endif
}

void FFlexVaultSourceControlProvider::HandleCommandNotifications(const FFlexVaultSourceControlCommand& InCommand)
{
#if SOURCE_CONTROL_WITH_SLATE
	bool bIsLaunchError = false;
	for (const FText& ErrorMsg : InCommand.ResultInfo.ErrorMessages)
	{
		if (ErrorMsg.ToString().Contains(TEXT("Failed to launch FlexVault SCM executable")))
		{
			bIsLaunchError = true;
			break;
		}
	}

	if (bIsLaunchError)
	{
		FNotificationInfo Info(LOCTEXT("FlexVaultLaunchErrorNotification", "FlexVault: Failed to launch SCM executable. Please verify your Binary Path in Developer Settings."));
		Info.ExpireDuration = 6.0f;
		Info.bUseSuccessFailIcons = true;
		FSlateNotificationManager::Get().AddNotification(Info);
		return;
	}

	// Broker refused this fxv as too old (exit code 94). Shown once; signing in would not help.
	if (!InCommand.bCommandSuccessful && !InCommand.IsCanceled() &&
		IsFlexVaultClientUpgradeRequired(InCommand.LastExitCode, InCommand.BrokerError))
	{
		NotifyClientUpgradeRequired(InCommand.BrokerError, InCommand.Operation->GetName());
		return;
	}

	// Structured broker auth error (exit code 95 or `broker-error` envelope) across any operation
	const bool bIsBrokerAuthRequired = (!InCommand.bCommandSuccessful && !InCommand.IsCanceled()) &&
		(InCommand.LastExitCode == FlexVaultExitCodes::AuthRequired ||
		 (InCommand.BrokerError.IsSet() && InCommand.BrokerError->IsAuthRequired()));

	if (bIsBrokerAuthRequired)
	{
		NotifyBrokerSignInRequired(InCommand.BrokerError, InCommand.Operation->GetName(), InCommand.BinaryPath, InCommand.WorkspacePath, /*bOpenMessageLog=*/true);
		return;
	}

	const bool bIsConnect = (InCommand.Operation->GetName() == FlexVaultSourceControlConstants::Connect);
	if (bIsConnect && (!InCommand.bCommandSuccessful || InCommand.IsCanceled()))
	{
		TSharedRef<FConnect, ESPMode::ThreadSafe> ConnectOp = StaticCastSharedRef<FConnect>(InCommand.Operation);
		FText ErrorText = ConnectOp->GetErrorText();
		if (ErrorText.IsEmpty() && InCommand.ResultInfo.ErrorMessages.Num() > 0)
		{
			ErrorText = InCommand.ResultInfo.ErrorMessages.Last();
		}

		const FString ErrorStr = ErrorText.ToString();
		FText NotificationTitle;
		FText NotificationSubText;
		if (IsFlexVaultRepositoryUpgradeRequired(InCommand.LastExitCode, ErrorStr))
		{
			// The CLI's message names the `fxv repo upgrade` command to run.
			NotificationTitle = LOCTEXT("FlexVaultRepoUpgradeNotification", "FlexVault: Repository format needs an upgrade.");
			NotificationSubText = ErrorText;
		}
		else if (IsFlexVaultFormatIncompatibilityError(ErrorStr))
		{
			NotificationTitle = LOCTEXT("FlexVaultFormatErrorNotification", "FlexVault: Workspace format is incompatible with this fxv.");
			NotificationSubText = ErrorText;
		}
		else if (ErrorStr.Contains(TEXT("Incompatible FlexVault CLI version")))
		{
			NotificationTitle = FText::Format(LOCTEXT("FlexVaultVersionMismatchNotification", "FlexVault: {0}"), ErrorText);
		}
		else
		{
			NotificationTitle = FText::Format(LOCTEXT("FlexVaultConnectFailedNotification", "FlexVault: Failed to connect ({0})"), ErrorText);
		}

		FNotificationInfo Info(NotificationTitle);
		Info.SubText = NotificationSubText;
		SetupErrorNotificationDefaults(Info);

		TSharedRef<TSharedPtr<SNotificationItem>> NotificationHandle = MakeShared<TSharedPtr<SNotificationItem>>();
		AddStandardErrorNotificationButtons(Info, NotificationHandle);

		*NotificationHandle = FSlateNotificationManager::Get().AddNotification(Info);
		if (NotificationHandle->IsValid())
		{
			(*NotificationHandle)->SetCompletionState(SNotificationItem::CS_Fail);
		}

		FMessageLog SourceControlLog("SourceControl");
		SourceControlLog.Error(FText::Format(LOCTEXT("FlexVaultConnectLogEntry", "FlexVault SCM connection failed: {0}"), ErrorText));
		SourceControlLog.Open(EMessageSeverity::Error, true);
	}

	const bool bIsCheckIn = (InCommand.Operation->GetName() == FlexVaultSourceControlConstants::CheckIn);
	if (bIsCheckIn && (!InCommand.bCommandSuccessful || InCommand.IsCanceled()))
	{
		FText ErrorText;
		for (const FText& Err : InCommand.ResultInfo.ErrorMessages)
		{
			const FString Msg = Err.ToString();
			if (Msg.Contains(TEXT("No user is logged in")) ||
			    Msg.Contains(TEXT("unable to establish a logged-in")) ||
			    Msg.Contains(TEXT("not logged in")))
			{
				ErrorText = Err;
				break;
			}
		}

		if (ErrorText.IsEmpty() && InCommand.ResultInfo.ErrorMessages.Num() > 0)
		{
			ErrorText = InCommand.ResultInfo.ErrorMessages.Last();
		}
		if (ErrorText.IsEmpty())
		{
			ErrorText = LOCTEXT("CheckInFailedGeneric", "Check-in operation failed.");
		}

		const FString ErrorStr = ErrorText.ToString();
		const bool bIsLoginError = ErrorStr.Contains(TEXT("No user is logged in")) ||
		                           ErrorStr.Contains(TEXT("unable to establish a logged-in")) ||
		                           ErrorStr.Contains(TEXT("not logged in"));

		FText NotificationTitle;
		FText NotificationSubText;
		if (bIsLoginError)
		{
			NotificationTitle = LOCTEXT("FlexVaultCheckInNoUserTitle", "FlexVault: Check-in blocked: no user logged in.");
			NotificationSubText = LOCTEXT("FlexVaultCheckInNoUserSubText", "Run 'fxv login <username>' in a terminal to authenticate before submitting.");
		}
		else
		{
			NotificationTitle = LOCTEXT("FlexVaultCheckInFailedTitle", "FlexVault: Check-in failed.");
			NotificationSubText = SummarizeErrorForToast(ErrorText, InCommand.BrokerError);
			if (InCommand.BrokerError.IsSet() && InCommand.BrokerError->IsNetworkUnreachable())
			{
				LastRemoteError = NotificationSubText;
				OutputStateChangedEvent();
			}
		}

		FNotificationInfo Info(NotificationTitle);
		Info.SubText = NotificationSubText;
		SetupErrorNotificationDefaults(Info);

		TSharedRef<TSharedPtr<SNotificationItem>> NotificationHandle = MakeShared<TSharedPtr<SNotificationItem>>();

		if (bIsLoginError)
		{
			CurrentUser.Empty();

			const FString BinaryPath = InCommand.BinaryPath;
			const FString WorkspacePath = InCommand.WorkspacePath;
			Info.ButtonDetails.Add(FNotificationButtonInfo(
				LOCTEXT("FlexVaultLoginButton", "Log In..."),
				FText(),
				FSimpleDelegate::CreateLambda([NotificationHandle, BinaryPath, WorkspacePath]()
				{
					FString LoggedInUser;
					if (SFlexVaultLoginDialog::ShowModal(BinaryPath, WorkspacePath, LoggedInUser))
					{
						if (ISourceControlModule::Get().IsEnabled())
						{
							ISourceControlProvider& ActiveProvider = ISourceControlModule::Get().GetProvider();
							if (ActiveProvider.GetName() == TEXT("FlexVault"))
							{
								FFlexVaultSourceControlProvider& FxvProvider = static_cast<FFlexVaultSourceControlProvider&>(ActiveProvider);
								FxvProvider.SetCurrentUser(LoggedInUser);
								FxvProvider.OutputStateChangedEvent();
							}
						}

						if (NotificationHandle->IsValid())
						{
							(*NotificationHandle)->SetText(FText::Format(
								LOCTEXT("FlexVaultLoggedInNotification", "Logged in as '{0}'."),
								FText::FromString(LoggedInUser)
							));
							(*NotificationHandle)->SetSubText(LOCTEXT("FlexVaultReadyToSubmit", "You can now submit your changes."));
							(*NotificationHandle)->SetCompletionState(SNotificationItem::CS_Success);
							(*NotificationHandle)->SetExpireDuration(3.0f);
							(*NotificationHandle)->ExpireAndFadeout();
						}
					}
				}),
				SNotificationItem::CS_Fail));

			Info.ButtonDetails.Add(FNotificationButtonInfo(
				LOCTEXT("FlexVaultCopyLoginCommand", "Copy 'fxv login'"),
				FText(),
				FSimpleDelegate::CreateLambda([NotificationHandle]()
				{
					FPlatformApplicationMisc::ClipboardCopy(TEXT("fxv login "));
					if (NotificationHandle->IsValid())
					{
						(*NotificationHandle)->SetText(LOCTEXT("FlexVaultCopiedLogin", "Copied 'fxv login ' to clipboard."));
						(*NotificationHandle)->SetSubText(LOCTEXT("FlexVaultCopiedLoginSub", "Paste in a terminal, add your username, and press Enter."));
						(*NotificationHandle)->SetCompletionState(SNotificationItem::CS_Success);
						(*NotificationHandle)->SetExpireDuration(3.0f);
						(*NotificationHandle)->ExpireAndFadeout();
					}
				}),
				SNotificationItem::CS_Fail));
		}

		AddStandardErrorNotificationButtons(Info, NotificationHandle);

		*NotificationHandle = FSlateNotificationManager::Get().AddNotification(Info);
		if (NotificationHandle->IsValid())
		{
			(*NotificationHandle)->SetCompletionState(SNotificationItem::CS_Fail);
		}

		FMessageLog SourceControlLog("SourceControl");
		SourceControlLog.Error(FText::Format(LOCTEXT("FlexVaultCheckInLogEntry", "FlexVault SCM Check-in failed: {0}"), ErrorText));
		if (bIsLoginError)
		{
			SourceControlLog.Info(LOCTEXT("FlexVaultCheckInLoginInstruction", "To fix: Open a terminal in the project directory and run 'fxv login <username>', then retry submitting."));
		}
		SourceControlLog.Open(EMessageSeverity::Error, true);
	}
	else if (!bIsConnect && !bIsCheckIn && (!InCommand.bCommandSuccessful || InCommand.IsCanceled()))
	{
		if (InCommand.ResultInfo.ErrorMessages.Num() > 0 &&
		    InCommand.Operation->GetName() != FlexVaultSourceControlConstants::UpdateStatus)
		{
			FText ErrorText = InCommand.ResultInfo.ErrorMessages.Last();
			FNotificationInfo Info(FText::Format(LOCTEXT("FlexVaultOperationFailedTitle", "FlexVault: {0} operation failed."), FText::FromName(InCommand.Operation->GetName())));
			Info.SubText = SummarizeErrorForToast(ErrorText);
			SetupErrorNotificationDefaults(Info);

			TSharedRef<TSharedPtr<SNotificationItem>> NotificationHandle = MakeShared<TSharedPtr<SNotificationItem>>();
			AddStandardErrorNotificationButtons(Info, NotificationHandle);

			*NotificationHandle = FSlateNotificationManager::Get().AddNotification(Info);
			if (NotificationHandle->IsValid())
			{
				(*NotificationHandle)->SetCompletionState(SNotificationItem::CS_Fail);
			}

			FMessageLog SourceControlLog("SourceControl");
			SourceControlLog.Error(FText::Format(LOCTEXT("FlexVaultOperationFailedLog", "FlexVault SCM {0} failed: {1}"), FText::FromName(InCommand.Operation->GetName()), ErrorText));
			SourceControlLog.Open(EMessageSeverity::Error, true);
		}
	}
#endif
}

ECommandResult::Type FFlexVaultSourceControlProvider::ExecuteSynchronousCommand(TUniquePtr<FFlexVaultSourceControlCommand> InCommand, const FText& Task)
{
	UE_LOG(LogFlexVault, Verbose, TEXT("FlexVault SCM: ExecuteSynchronousCommand starting for operation: %s"), *InCommand->Operation->GetName().ToString());
	if (GThreadPool == nullptr)
	{
		UE_LOG(LogFlexVault, Error, TEXT("FlexVault SCM: ExecuteSynchronousCommand failed, GThreadPool is null."));
		InCommand->OperationCompleteDelegate.ExecuteIfBound(InCommand->Operation, ECommandResult::Failed);
		return ECommandResult::Failed;
	}

	FScopedSourceControlProgress Progress(Task);

	FFlexVaultSourceControlCommand* CommandPtr = InCommand.Get();

	// Queue background work on Unreal Engine thread pool manually to bypass IssueCommand ownership release
	CommandQueue.Add(CommandPtr);
	GThreadPool->AddQueuedWork(CommandPtr);

	// Wait directly until the background worker thread sets bExecuteProcessed.
	// We must NOT rely on Tick() to process completed commands here because Tick() early-returns
	// when IsAsyncLoading() or IsGarbageCollecting() is true (e.g., during engine startup).
	// Bypassing Tick() for synchronous calls prevents main thread deadlocks/hangs during launch while
	// preserving Tick()'s async-loading safety guard for asynchronous operations.
	const double StartWaitTime = FPlatformTime::Seconds();
	const UFlexVaultSourceControlDeveloperSettings* Settings = UObjectInitialized() ? GetDefault<UFlexVaultSourceControlDeveloperSettings>() : nullptr;
	const double TimeoutSeconds = (Settings && Settings->CommandTimeoutSeconds > 0.0) ? Settings->CommandTimeoutSeconds : 30.0;
	while (!CommandPtr->bExecuteProcessed.Load())
	{
		Progress.Tick();
		FPlatformProcess::Sleep(0.01f);
		if (!CommandPtr->IsCanceled() && (FPlatformTime::Seconds() - StartWaitTime > TimeoutSeconds))
		{
			// Cooperatively cancel rather than reclaiming/deleting the command out from under the
			// thread pool: Cancel() is observed by RunFlexVaultCommand's poll loop (worker thread),
			// which terminates the underlying 'fxv' child process and lets DoWork() return promptly.
			// This mirrors how the Perforce plugin's synchronous wait is cancelled cooperatively rather
			// than the wait loop unilaterally giving up on the command object while the pool still owns it.
			UE_LOG(LogFlexVault, Error, TEXT("FlexVault SCM: Synchronous command timed out after %.1f seconds; canceling."), TimeoutSeconds);
			CommandPtr->Cancel();
		}
	}

	// Remove from CommandQueue and return results directly on the calling thread
	CommandQueue.Remove(CommandPtr);

	HandleCommandNotifications(*CommandPtr);

	const bool bIsConnect = (CommandPtr->Operation->GetName() == FlexVaultSourceControlConstants::Connect);
	if (bIsConnect)
	{
		OnConnectOperationComplete(CommandPtr->bCommandSuccessful && !CommandPtr->IsCanceled());
	}

	const ECommandResult::Type Result = CommandPtr->ReturnResults();

	UE_LOG(LogFlexVault, Verbose, TEXT("FlexVault SCM: ExecuteSynchronousCommand finished for operation: %s, Result=%d"), *CommandPtr->Operation->GetName().ToString(), (int32)Result);

	// InCommand will go out of scope and delete the heap-allocated command automatically and safely.
	return Result;
}

ECommandResult::Type FFlexVaultSourceControlProvider::IssueCommand(TUniquePtr<FFlexVaultSourceControlCommand> InCommand, const bool bSynchronous)
{
	UE_LOG(LogFlexVault, Verbose, TEXT("FlexVault SCM: IssueCommand: %s, bSynchronous=%d"), *InCommand->Operation->GetName().ToString(), bSynchronous ? 1 : 0);
	InCommand->BinaryPath = TEXT("fxv");
	InCommand->WorkspacePath = FindFlexVaultWorkspaceRoot();
	if (UObjectInitialized())
	{
		if (const UFlexVaultSourceControlDeveloperSettings* Settings = GetDefault<UFlexVaultSourceControlDeveloperSettings>())
		{
			InCommand->BinaryPath = Settings->GetEffectiveBinaryPath();
			InCommand->CommandCancelGracePeriodSeconds = Settings->CommandCancelGracePeriodSeconds;
		}
	}
	if (bSynchronous)
	{
		const FText Task = InCommand->Operation->GetInProgressString();
		return ExecuteSynchronousCommand(MoveTemp(InCommand), Task);
	}
	else
	{
		if (GThreadPool == nullptr)
		{
			UE_LOG(LogFlexVault, Error, TEXT("FlexVault SCM: IssueCommand failed, GThreadPool is null."));
			InCommand->OperationCompleteDelegate.ExecuteIfBound(InCommand->Operation, ECommandResult::Failed);
			return ECommandResult::Failed;
		}
		FFlexVaultSourceControlCommand* CommandPtr = InCommand.Release();
		CommandQueue.Add(CommandPtr);
		// Queue background work on Unreal Engine thread pool
		GThreadPool->AddQueuedWork(CommandPtr);
		return ECommandResult::Succeeded;
	}
}

ECommandResult::Type FFlexVaultSourceControlProvider::SwitchWorkspace(
	FStringView NewWorkspaceName,
	FSourceControlResultInfo& OutResultInfo,
	FString* OutOldWorkspaceName
)
{
	if (OutOldWorkspaceName != nullptr)
	{
		*OutOldWorkspaceName = CurrentBranch;
	}

	if (!IsEnabled() || !IsAvailable())
	{
		OutResultInfo.ErrorMessages.Add(LOCTEXT("SwitchWorkspaceNotAvailable", "FlexVault: Source control provider is not currently available."));
		return ECommandResult::Failed;
	}

	if (NewWorkspaceName.IsEmpty())
	{
		OutResultInfo.ErrorMessages.Add(LOCTEXT("SwitchWorkspaceEmptyBranch", "FlexVault: Target branch name cannot be empty."));
		return ECommandResult::Failed;
	}

	FString BinaryPath = TEXT("fxv");
	if (UObjectInitialized())
	{
		if (const UFlexVaultSourceControlDeveloperSettings* Settings = GetDefault<UFlexVaultSourceControlDeveloperSettings>())
		{
			BinaryPath = Settings->GetEffectiveBinaryPath();
		}
	}
	const FString WorkspacePath = FindFlexVaultWorkspaceRoot();
	const FString TargetBranch(NewWorkspaceName);

	TArray<FString> UpdatedFiles;
	TArray<FString> ConflictedFiles;

	// NOTE: ISourceControlProvider::SwitchWorkspace is an engine-defined synchronous interface method.
	// Branch switching alters workspace files on disk and invalidates the state cache immediately before
	// the editor reloads changed packages, so this operation runs synchronously on the calling thread.
	UE_LOG(LogFlexVault, Display, TEXT("FlexVault SCM: Switching branch to '%s'..."), *TargetBranch);

	bool bSucceeded = RunFlexVaultBranchSwitch(BinaryPath, WorkspacePath, TargetBranch, UpdatedFiles, ConflictedFiles, OutResultInfo);
	if (bSucceeded)
	{
		CurrentBranch = TargetBranch;
		InvalidateStateCache();
		OutputStateChangedEvent();

		OutResultInfo.InfoMessages.Add(FText::Format(
			LOCTEXT("SwitchWorkspaceSuccess", "Successfully switched to branch '{0}' ({1} file(s) updated, {2} conflict(s))."),
			FText::FromString(TargetBranch),
			FText::AsNumber(UpdatedFiles.Num()),
			FText::AsNumber(ConflictedFiles.Num())
		));

		UE_LOG(LogFlexVault, Display, TEXT("FlexVault SCM: Switched to branch '%s' (%d updated, %d conflicts)."),
			*TargetBranch, UpdatedFiles.Num(), ConflictedFiles.Num());

		return ECommandResult::Succeeded;
	}

	return ECommandResult::Failed;
}

bool FFlexVaultSourceControlProvider::EnsureUserLoggedInBeforeCheckIn()
{
	FString BinaryPath = TEXT("fxv");
	FString WorkspacePath = FindFlexVaultWorkspaceRoot();
	if (UObjectInitialized())
	{
		if (const UFlexVaultSourceControlDeveloperSettings* Settings = GetDefault<UFlexVaultSourceControlDeveloperSettings>())
		{
			BinaryPath = Settings->GetEffectiveBinaryPath();
		}
	}

	// For broker workspaces, never fall through to the legacy username dialog.
	// If we already know auth is missing/expired, prompt for browser sign-in now;
	// otherwise let CheckInWorker run `fxv publish` (which will exit 95 if the token expired).
	if (IsBrokerWorkspace())
	{
		if (!AuthInfo.NeedsLogin())
		{
			return true;
		}
#if SOURCE_CONTROL_WITH_SLATE
		if (FApp::IsUnattended() || !IsInGameThread() || !FSlateApplication::IsInitialized())
		{
			return true;
		}

		FString LoggedInUser;
		FString LoggedInEmail;
		if (SFlexVaultLoginDialog::ShowModal(BinaryPath, WorkspacePath, LoggedInUser, /*bInIsBrokerWorkspace=*/true, RemoteInfo.BrokerUrl, &LoggedInEmail))
		{
			ApplyBrokerLoginSuccess(LoggedInUser, LoggedInEmail);
			return true;
		}

		return false;
#else
		return true;
#endif
	}

	// In the common path where a user is already authenticated in this session, this is an instant
	// in-memory check (0ms). When logged out, the check runs on the Game Thread because Slate modal
	// windows (SFlexVaultLoginDialog) cannot be created from background worker threads.
	if (CurrentUser.IsEmpty())
	{
		FSourceControlResultInfo ResultInfo;
		FString DetectedUser;
		if (EnsureFlexVaultLoggedIn(BinaryPath, WorkspacePath, ResultInfo, nullptr, &DetectedUser))
		{
			SetCurrentUser(DetectedUser);
			return true;
		}
	}
	else
	{
		return true;
	}

#if SOURCE_CONTROL_WITH_SLATE
	// In unattended / non-game-thread / non-Slate contexts (e.g. CI/CD automation tests, commandlets),
	// interactive modal dialogs cannot be displayed. We return true here to allow the command to proceed
	// to FFlexVaultCheckInWorker::Execute(), which performs hard validation via EnsureFlexVaultLoggedIn()
	// and fails with structured ResultInfo error messages instead of silently cancelling the operation.
	if (FApp::IsUnattended() || !IsInGameThread() || !FSlateApplication::IsInitialized())
	{
		return true;
	}

	FString LoggedInUser;
	if (SFlexVaultLoginDialog::ShowModal(BinaryPath, WorkspacePath, LoggedInUser))
	{
		SetCurrentUser(LoggedInUser);
		OutputStateChangedEvent();
		return true;
	}

	return false;
#else
	return true;
#endif
}

void FFlexVaultSourceControlProvider::OutputStateChangedEvent()
{
	if (!GIsInitialLoad && !IsGarbageCollecting() && !IsAsyncLoading())
	{
		OnSourceControlStateChanged.Broadcast();
	}
}

#undef LOCTEXT_NAMESPACE
