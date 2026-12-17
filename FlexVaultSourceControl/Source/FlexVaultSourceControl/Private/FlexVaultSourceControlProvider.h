// Copyright (c) 2025-2026 FlexVault Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Runtime/Launch/Resources/Version.h"
#include "ISourceControlProvider.h"
#include "ISourceControlState.h"
#include "FlexVaultSourceControlState.h"
#include "Workers/FlexVaultSourceControlWorkerHelper.h"

namespace FlexVaultSourceControlConstants
{
	extern const FName Connect;
	extern const FName UpdateStatus;
	extern const FName CheckOut;
	extern const FName CheckIn;
	extern const FName MarkForAdd;
	extern const FName Delete;
	extern const FName Copy;
	extern const FName Revert;
	extern const FName Sync;
	extern const FName GetSourceControlRevisionInfo;
}

class FFlexVaultSourceControlCommand;
class IFlexVaultSourceControlWorker;

class FFlexVaultSourceControlProvider : public ISourceControlProvider
{
public:
	FFlexVaultSourceControlProvider();
	virtual ~FFlexVaultSourceControlProvider();

	/* ISourceControlProvider implementation */
	virtual void Init(bool bForceConnection = true) override;
	virtual FInitResult Init(EInitFlags Flags) override;
	virtual void Close() override;
	virtual FText GetStatusText() const override;
	virtual TMap<EStatus, FString> GetStatus() const override;
	virtual bool IsEnabled() const override;
	virtual bool IsAvailable() const override;
	virtual const FName& GetName() const override;
	virtual bool QueryStateBranchConfig(const FString& ConfigSrc, const FString& ConfigDest) override { return false; }
	virtual void RegisterStateBranches(const TArray<FString>& BranchNames, const FString& ContentRootIn) override {}
	virtual void RegisterStateBranches(const TArray<FString>& BranchNames, const TArray<FString>& ContentRootsIn) override {}
	virtual int32 GetStateBranchIndex(const FString& BranchName) const override { return INDEX_NONE; }
	virtual bool GetStateBranchAtIndex(int32 BranchIndex, FString& OutBranchName) const override { return false; }
	virtual ECommandResult::Type GetState(const TArray<FString>& InFiles, TArray<FSourceControlStateRef>& OutState, EStateCacheUsage::Type InStateCacheUsage) override;
	virtual ECommandResult::Type GetState(const TArray<FSourceControlChangelistRef>& InChangelists, TArray<FSourceControlChangelistStateRef>& OutState, EStateCacheUsage::Type InStateCacheUsage) override { return ECommandResult::Failed; }
	virtual TArray<FSourceControlStateRef> GetCachedStateByPredicate(TFunctionRef<bool(const FSourceControlStateRef&)> Predicate) const override;
	virtual FDelegateHandle RegisterSourceControlStateChanged_Handle(const FSourceControlStateChanged::FDelegate& SourceControlStateChanged) override;
	virtual void UnregisterSourceControlStateChanged_Handle(FDelegateHandle Handle) override;
	virtual ECommandResult::Type Execute(const FSourceControlOperationRef& InOperation, FSourceControlChangelistPtr InChangelist, const TArray<FString>& InFiles, EConcurrency::Type InConcurrency = EConcurrency::Synchronous, const FSourceControlOperationComplete& InOperationCompleteDelegate = FSourceControlOperationComplete()) override;
	virtual bool CanExecuteOperation(const FSourceControlOperationRef& InOperation) const override;
	virtual bool CanCancelOperation(const FSourceControlOperationRef& InOperation) const override { return false; }
	virtual void CancelOperation(const FSourceControlOperationRef& InOperation) override {}
	// NOTE: Using a Git-like edit-based workflow (files always writable, no checkouts).
	// We may want to change this later to return true if we want closer behavior matching Perforce (e.g., for exclusive lock coordination).
	virtual bool UsesLocalReadOnlyState() const override { return false; }
	virtual bool UsesChangelists() const override { return false; }
	virtual bool UsesUncontrolledChangelists() const override { return false; }
	// NOTE: Using a Git-like edit-based workflow. May change this later to return true for Perforce-like checkouts.
	virtual bool UsesCheckout() const override { return false; }
	virtual bool UsesFileRevisions() const override { return true; }
	// NOTE: Returning true here informs the Editor that FlexVault uses Git-like point-in-time snapshots/local drafts.
	// When true, the Editor enforces that the local workspace is fully synchronized (up-to-date) with the remote head 
	// before allowing a Check-In (Submit), prompting the Editor to query HasChangesToSync() and conditionally run SyncLatest().
	// NOTE: In the future, sync will act like Perforce in that it will be a rebase+sync such that you don't need to be at HEAD to commit, 
	// you just need to have resolved any conflicts.
	virtual bool UsesSnapshots() const override { return true; }
	virtual bool AllowsDiffAgainstDepot() const override { return true; }
	// In UE 5.8+, these are pure virtuals on ISourceControlProvider.
	virtual bool UsesSoftRevertOnDelete() const override { return false; }
	virtual TOptional<bool> HasChangesToSync() const override { return bHasChangesToSync; }
	virtual TOptional<bool> HasChangesToCheckIn() const override { return TOptional<bool>(); }
	void SetHasChangesToSync(TOptional<bool> InHasChangesToSync) { bHasChangesToSync = InHasChangesToSync; }
	void OutputStateChangedEvent();
	virtual void Tick() override;
	virtual TArray<TSharedRef<class ISourceControlLabel>> GetLabels(const FString& InMatchingSpec) const override { return TArray<TSharedRef<class ISourceControlLabel>>(); }
	virtual TArray<FSourceControlChangelistRef> GetChangelists(EStateCacheUsage::Type InStateCacheUsage) override { return TArray<FSourceControlChangelistRef>(); }

	virtual bool TryToDownloadFileFromBackgroundThread(const TSharedRef<class FDownloadFile>& InOperation, const TArray<FString>& InFiles) override { return false; }
	virtual ECommandResult::Type SwitchWorkspace(FStringView NewWorkspaceName, FSourceControlResultInfo& OutResultInfo, FString* OutOldWorkspaceName = nullptr) override;

	const FString& GetCurrentBranch() const { return CurrentBranch; }
	const FString& GetCurrentUser() const { return CurrentUser; }
	void SetCurrentBranch(const FString& InBranch) { CurrentBranch = InBranch; }
	void SetCurrentUser(const FString& InUser) { CurrentUser = InUser; }
	const FString& GetCurrentHeadCommit() const { return CurrentHeadCommit; }
	void SetCurrentHeadCommit(const FString& InHeadCommit) { CurrentHeadCommit = InHeadCommit; }

	const FFlexVaultRemoteInfo& GetRemoteInfo() const { return RemoteInfo; }
	void SetRemoteInfo(const FFlexVaultRemoteInfo& InRemoteInfo) { RemoteInfo = InRemoteInfo; }
	const FFlexVaultAuthInfo& GetAuthInfo() const { return AuthInfo; }
	/** Updates the cached broker auth state and prompts for sign-in once when a broker session is reported missing or expired. */
	void SetAuthInfo(const FFlexVaultAuthInfo& InAuthInfo);
	void ApplyBrokerLoginSuccess(const FString& InUsername, const FString& InEmail);
	bool IsBrokerWorkspace() const { return RemoteInfo.IsBroker(); }

	const TArray<FString>& GetLastSyncedFiles() const { return LastSyncedFiles; }
	void SetLastSyncedFiles(const TArray<FString>& InFiles) { LastSyncedFiles = InFiles; }

	/** Returns the most recent connection error message, if any. */
	const FText& GetLastConnectionError() const { return LastConnectionError; }

	/** Sets the most recent connection error message. */
	void SetLastConnectionError(const FText& InError) { LastConnectionError = InError; }

#if SOURCE_CONTROL_WITH_SLATE
	virtual TSharedRef<class SWidget> MakeSettingsWidget() const override;
#endif

	using ISourceControlProvider::Execute;

	TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe> GetStateInternal(const FString& InFilename);
	bool RemoveFileFromCache(const FString& Filename);

	/** Flush all cached file states. Call after workspace-wide operations (e.g. full sync)
	 *  whose scope cannot be bounded to a known file list. The next GetState() call will
	 *  trigger a fresh UpdateStatus query for any requested file. */
	void InvalidateStateCache();

	/** Returns true if a command for the given operation name is currently queued or running.
	 *  For ad-hoc callers outside the normal Execute() path (e.g. FFlexVaultAutoSnapshot's
	 *  periodic check) that want to avoid spawning a redundant concurrent CLI call for an
	 *  operation someone else already has in flight. Game-thread only, like CommandQueue itself. */
	bool HasOperationInFlight(const FName& InOperationName) const;

	/** Returns true if an asynchronous command is currently queued or executing in the thread pool. */
	bool IsExecutingCommand() const { return CommandQueue.Num() > 0; }

	/** Records a remote reachability error (e.g. from periodic fetch) and notifies the user once on transition. */
	void SetRemoteUnreachableError(const FText& InError);

	/** Clears any recorded remote reachability error after a successful remote operation. */
	void ClearRemoteUnreachableError();

	/** Handles a failed fxv run that has no command object (e.g. the periodic fetch). When the failure is a
	 *  broker sign-in (exit 95) or client upgrade (exit 94) error, shows the matching notification and returns
	 *  true, so the caller doesn't report it as a network problem. Game thread only. */
	bool HandleBackgroundBrokerFailure(int32 InExitCode, const TOptional<FFlexVaultBrokerError>& InBrokerError, const FName& InOperationName);

	/** Records a successful background broker call (the periodic fetch): clears the background sign-in or upgrade
	 *  problem, so a later failure prompts again. Game thread only. */
	void HandleBackgroundBrokerSuccess();

private:
	virtual TUniquePtr<ISourceControlProvider> Create(const FStringView& OwnerName, const FSourceControlInitSettings& InInitialSettings) const override;

	TSharedPtr<IFlexVaultSourceControlWorker, ESPMode::ThreadSafe> CreateWorker(const FName& InOperationName);
	ECommandResult::Type ExecuteSynchronousCommand(TUniquePtr<FFlexVaultSourceControlCommand> InCommand, const FText& Task);
	ECommandResult::Type IssueCommand(TUniquePtr<FFlexVaultSourceControlCommand> InCommand, const bool bSynchronous);
	void OnConnectOperationComplete(bool bSuccess);
	void HandleCommandNotifications(const FFlexVaultSourceControlCommand& InCommand);
	void NotifyClientUpgradeRequired(const TOptional<FFlexVaultBrokerError>& InBrokerError, const FName& InOperationName);
	void NotifyBrokerSignInRequired(const TOptional<FFlexVaultBrokerError>& InBrokerError, const FName& InOperationName, const FString& InBinaryPath, const FString& InWorkspacePath, bool bOpenMessageLog);
	/** Shows the sign-in prompt for a problem found in the background, once until it is resolved. Deferred until the
	 *  editor main window exists, and skipped in commandlets, unattended runs and automation tests. */
	void PromptBackgroundSignIn(const TOptional<FFlexVaultBrokerError>& InBrokerError, const FName& InOperationName);
	void OnMainFrameCreated(TSharedPtr<class SWindow> InRootWindow, bool bIsRunningStartupDialog);
	void UnregisterMainFrameCreated();
	bool EnsureUserLoggedInBeforeCheckIn();

private:
	FString OwnerName;

	/** Flag indicating whether the provider is currently enabled/active */
	bool bIsEnabled;

	/** Flag indicating connection status */
	bool bServerAvailable;

	/** Current active branch in workspace */
	FString CurrentBranch;

	/** Current logged-in user in workspace */
	FString CurrentUser;

	/** Current workspace head commit change ID (e.g. 'main.7') */
	FString CurrentHeadCommit;

	/** Remote configuration from `fxv status --format json` (v2.2+) */
	FFlexVaultRemoteInfo RemoteInfo;

	/** Broker authentication state from `fxv status --format json` (v2.2+) */
	FFlexVaultAuthInfo AuthInfo;

	/** Files updated in the most recent sync operation */
	TArray<FString> LastSyncedFiles;

	/** Most recent connection error detail for tooltip / status text */
	FText LastConnectionError;

	/** Most recent remote reachability error (e.g. broker/network unreachable during background fetch) */
	FText LastRemoteError;

	/** Cached files state map */
	TMap<FString, TSharedRef<FFlexVaultSourceControlState, ESPMode::ThreadSafe>> StateCache;
	mutable FRWLock StateCacheLock;

	/** Queue containing asynchronous active tasks */
	TArray<FFlexVaultSourceControlCommand*> CommandQueue;

	/** Delegate for status updates notification */
	FSourceControlStateChanged OnSourceControlStateChanged;

	/** Files pending status updates, collected over the frame and batched into a single command */
	TSet<FString> PendingStatusUpdates;
	bool bStatusUpdateDelayed;
	TOptional<bool> bHasChangesToSync;

	/** Set once a sign-in prompt has been shown for a problem found in the background (status or periodic fetch),
	 *  so those checks don't repeat it every cycle. Cleared when the user signs in. */
	bool bBackgroundSignInPrompted = false;

	/** Sign-in or upgrade refusal from a background broker call, shown in the status text until a background call
	 *  succeeds (or the user signs in). Status runs without contacting the broker, so it can't report these itself. */
	bool bBackgroundAuthRefused = false;
	bool bBackgroundUpgradeRequired = false;

	/** Set while a background sign-in prompt waits for the editor main window. */
	FDelegateHandle MainFrameCreatedHandle;

#if SOURCE_CONTROL_WITH_SLATE
	/** Active broker auth-required notification, used to prevent duplicate toasts */
	TWeakPtr<class SNotificationItem> ActiveAuthNotification;

	/** Set once the client-upgrade-required toast has been shown, so it appears only once per connection. Command
	 *  failures still write their message log entry. */
	bool bClientUpgradeNotified = false;

	/** Active remote-unreachable warning notification, used to prevent duplicate toasts */
	TWeakPtr<class SNotificationItem> ActiveRemoteErrorNotification;
#endif
};

DECLARE_LOG_CATEGORY_EXTERN(LogFlexVault, Log, All);
