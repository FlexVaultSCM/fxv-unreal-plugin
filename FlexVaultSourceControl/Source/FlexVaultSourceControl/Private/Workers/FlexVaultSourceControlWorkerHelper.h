// Copyright (c) 2025-2026 FlexVault Inc. All Rights Reserved.
#pragma once

#include "CoreMinimal.h"
#include "SourceControlOperations.h"

struct FSourceControlResultInfo;
class FFlexVaultSourceControlCommand;

/**
 * Common SCM execution helper function
 */
struct FFlexVaultCommitMeta
{
	FString Branch;
	TOptional<uint64> PublishedRevision;
	FString CommitType;
	TOptional<uint64> DraftRevision;
	FString Description;
	FString Author;
	FString AuthorDetails;
	FDateTime Date;
};

struct FFlexVaultRevisionDetail
{
	int32 RevisionNumber;
	FString RevisionSpec;
	FString Description;
	FString UserName;
	FString Action;
	FDateTime Date;
	FString ContentAddress;
	int64 FileSize;
	FString RelativePath;
};

/**
 * Branch metadata extracted from 'fxv branch list --format json'
 */
struct FFlexVaultBranchInfo
{
	FString Branch;
	FString BranchUniqueId;
	FString BranchType; // "global" or "user"
	FString Owner;
	FString PublishedHead;
	FString DraftHead;
	bool bLocalOnly = false;
	bool bRetired = false;
};

/**
 * Builds the CLI args for `fxv snapshot -d <InDescription> --unattended --no-color`, shared by
 * FFlexVaultCheckInWorker's snapshot phase and FFlexVaultAutoSnapshot's background triggers so the
 * two argument lists can't drift apart.
 */
TArray<FString> BuildFlexVaultSnapshotArgs(const FString& InDescription);

/**
 * Global lock serializing every `fxv snapshot` CLI invocation against every other one. Check-in's
 * inline snapshot phase and FFlexVaultAutoSnapshot's background triggers have no other
 * coordination between them, and two concurrent `fxv snapshot` processes against the same
 * workspace isn't supported CLI usage. Hold this for the `fxv snapshot` RunFlexVaultCommand call
 * only, not for surrounding work (e.g. check-in's subsequent `fxv publish` isn't covered).
 */
FCriticalSection& GetFlexVaultSnapshotLock();

/**
 * Standard FlexVault CLI exit codes.
 */
namespace FlexVaultExitCodes
{
	/** Broker authentication is missing or expired (requires `fxv login`). */
	constexpr int32 AuthRequired = 95;
	/** The broker refused this fxv as too old (requires installing a newer fxv). */
	constexpr int32 ClientUpgradeRequired = 94;
	/** The repository is in an older format that this fxv reads only after `fxv repo upgrade`. */
	constexpr int32 RepositoryUpgradeRequired = 96;
}

/**
 * Remote configuration extracted from `fxv status --format json` (v2.2+).
 */
struct FFlexVaultRemoteInfo
{
	/** "broker", "direct", or "local_only" (empty for older CLI versions). */
	FString Mode;
	FString BrokerUrl;

	bool IsBroker() const { return Mode.Equals(TEXT("broker"), ESearchCase::IgnoreCase); }
	bool operator==(const FFlexVaultRemoteInfo& Other) const
	{
		return Mode == Other.Mode && BrokerUrl == Other.BrokerUrl;
	}
	bool operator!=(const FFlexVaultRemoteInfo& Other) const { return !(*this == Other); }
};

/**
 * Broker authentication state extracted from `fxv status --format json` (v2.2+).
 * Matches fxv-core's StatusAuthJson (`{ required, state, source }`) plus optional
 * in-session Identity populated after interactive `fxv login`.
 */
struct FFlexVaultAuthInfo
{
	bool bRequired = false;
	/** "authenticated", "unverified", "missing_token", "expired", "forbidden", or "offline". */
	FString State;
	/** "env", "keyring", or empty. */
	FString Source;
	/** Account email populated in-session after interactive `fxv login`. */
	FString Identity;

	bool NeedsLogin() const
	{
		return State.Equals(TEXT("missing_token"), ESearchCase::IgnoreCase) ||
			State.Equals(TEXT("expired"), ESearchCase::IgnoreCase);
	}
	bool operator==(const FFlexVaultAuthInfo& Other) const
	{
		return bRequired == Other.bRequired && State == Other.State && Source == Other.Source && Identity == Other.Identity;
	}
	bool operator!=(const FFlexVaultAuthInfo& Other) const { return !(*this == Other); }
};

/**
 * Structured broker error extracted from an error envelope's `payload.error_data`
 * (`kind: "broker-error"`).
 */
struct FFlexVaultBrokerError
{
	/** "not_authenticated", "token_expired", "forbidden", "network_unreachable", "invalid_broker_url". */
	FString Reason;
	FString BrokerUrl;
	FString Tenant;
	FString Repo;
	TOptional<int32> HttpStatus;
	/** Human-readable error message from outer `message.payload.message`. */
	FString Message;

	bool IsAuthRequired() const
	{
		return Reason.Equals(TEXT("not_authenticated"), ESearchCase::IgnoreCase) ||
			Reason.Equals(TEXT("token_expired"), ESearchCase::IgnoreCase);
	}

	bool IsNetworkUnreachable() const
	{
		return Reason.Equals(TEXT("network_unreachable"), ESearchCase::IgnoreCase);
	}

	bool IsClientUpgradeRequired() const
	{
		return Reason.Equals(TEXT("client_upgrade_required"), ESearchCase::IgnoreCase);
	}
};

/** True when a failed fxv run means the broker refused this fxv as too old (exit 94 or matching broker-error reason). */
inline bool IsFlexVaultClientUpgradeRequired(int32 ExitCode, const TOptional<FFlexVaultBrokerError>& BrokerError)
{
	return ExitCode == FlexVaultExitCodes::ClientUpgradeRequired ||
		(BrokerError.IsSet() && BrokerError->IsClientUpgradeRequired());
}

/** True when a failed fxv run got an HTTP answer from the broker, which proves the remote is reachable. fxv exits 95
 *  without any request when no token is stored, so exit 95 alone proves nothing; exit 94 always comes from a response. */
inline bool DidFlexVaultBrokerRespond(int32 ExitCode, const TOptional<FFlexVaultBrokerError>& BrokerError)
{
	return ExitCode == FlexVaultExitCodes::ClientUpgradeRequired ||
		(BrokerError.IsSet() && (BrokerError->HttpStatus.IsSet() || BrokerError->IsClientUpgradeRequired()));
}

/** User-facing text for a client-upgrade-required failure, including the CLI's message when available. */
inline FString BuildFlexVaultClientUpgradeMessage(const TOptional<FFlexVaultBrokerError>& BrokerError)
{
	const FString Detail = (BrokerError.IsSet() && !BrokerError->Message.IsEmpty())
		? BrokerError->Message
		: FString(TEXT("This fxv is older than the FlexVault broker supports."));
	return FString::Printf(TEXT("%s. Install a newer release of fxv, then reconnect."), *Detail.TrimEnd().TrimChar(TEXT('.')));
}

/**
 * Walks up from StartDir (defaulting to FPaths::ProjectDir()) looking for a `.fxv_workspace` directory.
 * Returns the normalized full path (with trailing slash) of the workspace root if found,
 * or falls back to the full normalized StartDir if no `.fxv_workspace` ancestor exists.
 */
FString FindFlexVaultWorkspaceRoot(const FString& StartDir = FString());

/**
 * Runs the FlexVault CLI as a child process and blocks the calling thread until it exits.
 * Cancellation support:
 *  - InCancelCommand: For provider-queued operations (FFlexVaultSourceControlCommand). Checks
 *    IsCanceled() and provides command metadata such as cancel grace periods.
 *  - InCancelToken: For ad-hoc or background tasks outside the command queue (e.g. periodic
 *    fetch, auto-snapshot). A lightweight atomic flag that triggers immediate process termination.
 * If InTimeoutSeconds is > 0, the process is also terminated after that duration as a fallback.
 * If OutReturnCode is non-null, it receives the process exit code (e.g. 95 for AuthRequired).
 */
bool RunFlexVaultCommand(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	const TArray<FString>& InArgs,
	TArray<FString>& OutOutputLines,
	FSourceControlResultInfo& OutResultInfo,
	bool bIgnoreError = false,
	const FFlexVaultSourceControlCommand* InCancelCommand = nullptr,
	double InTimeoutSeconds = 0.0,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken = nullptr,
	int32* OutReturnCode = nullptr
);

/**
 * Runs 'fxv cat <InRelativePath> -r <InRevision>' and streams the stdout bytes directly into InDestinationPath.
 * Unlike RunFlexVaultCommand, output is written as binary chunks directly to the destination file rather than
 * accumulated into memory or line-split as text. Blocks the calling thread with no timeout, matching
 * ISourceControlRevision::Get()'s synchronous contract.
 */
bool RunFlexVaultCatCommand(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	const FString& InRelativePath,
	const FString& InRevision,
	const FString& InDestinationPath,
	FSourceControlResultInfo& OutResultInfo
);

namespace FlexVaultCliCompatibility
{
	// See fxv-core/CHANGELOG.md for the "Breaking Changes" entries that justify this range.
	constexpr int32 MinMajor = 0, MinMinor = 11, MinPatch = 0;
	constexpr int32 MaxMajor = 2, MaxMinor = 0, MaxPatch = 0;

	inline FString GetMinVersionString()
	{
		return FString::Printf(TEXT("%d.%d.%d"), MinMajor, MinMinor, MinPatch);
	}

	inline FString GetMaxVersionString()
	{
		return FString::Printf(TEXT("%d.%d.%d"), MaxMajor, MaxMinor, MaxPatch);
	}

	inline const TCHAR* GetRemoteVersionJsonUrl()
	{
		return TEXT("https://github.com/FlexVaultSCM/fxv-unreal-plugin/releases/latest/download/version.json");
	}

	inline const TCHAR* GetPluginUpdateDocsUrl()
	{
		return TEXT("https://docs.fxv.dev/how-to/unreal-plugin/#updating-the-plugin");
	}
}

/**
 * Options for registering this plugin with fxv's integration registry.
 */
struct FFlexVaultIntegrationRegisterOptions
{
	/** Workspace path to associate the registration with. */
	FString Workspace;

	/** Version of the plugin. */
	FString PluginVersion;

	/** Minimum compatible fxv version, inclusive. */
	FString MinVersion;

	/** Maximum compatible fxv version, exclusive. */
	FString MaxVersion;
};

/**
 * Builds the CLI args for 'fxv integration register --name unreal ...', shared between
 * connection registration and tests.
 */
TArray<FString> BuildFlexVaultIntegrationRegisterArgs(const FFlexVaultIntegrationRegisterOptions& InOptions);

/**
 * Registers this plugin instance with fxv's integration registry for the given workspace.
 * Best-effort: failures are logged and never surfaced to the user or treated as fatal connection errors.
 */
bool RunFlexVaultIntegrationRegister(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	const FFlexVaultIntegrationRegisterOptions& InOptions,
	FSourceControlResultInfo& OutResultInfo,
	const FFlexVaultSourceControlCommand* InCancelCommand = nullptr
);

/**
 * Verifies that the FlexVault CLI version in the JSON envelope falls within this plugin's pinned
 * compatible range (see FlexVaultCliCompatibility for the current [Min, Max) bounds and the policy for widening them).
 */
bool CheckFlexVaultVersion(
	const TSharedPtr<class FJsonObject>& InEnvelope,
	FSourceControlResultInfo& OutResultInfo,
	FString* OutCliVersion = nullptr
);

/**
 * Parses a downloaded version.json manifest string. If the manifest declares a higher plugin_version
 * than InCurrentPluginVersion and InCurrentCliVersion satisfies remote cli_compatibility (if specified),
 * returns true and populates OutNewVersion and OutCliRange.
 */
bool ParseFlexVaultVersionManifest(
	const FString& InJsonText,
	const FString& InCurrentPluginVersion,
	const FString& InCurrentCliVersion,
	FString& OutNewVersion,
	FString& OutCliRange
);

/**
 * Asynchronously checks remote version.json manifest for plugin updates.
 * If a newer compatible version is available, logs a notice to the Output Log.
 * Throttled so it executes at most once per editor session.
 */
void CheckForRemotePluginUpdateAsync(
	const FString& InCurrentPluginVersion,
	const FString& InCurrentCliVersion
);

/**
 * Extracts the workspace's current logged-in username (message.payload.current_user) from an
 * `fxv status --format json` envelope. Returns false (leaving OutCurrentUser empty) if the envelope
 * is malformed or the field is absent, which is the normal shape when nobody is logged in.
 */
bool ParseFlexVaultCurrentUser(
	const TSharedPtr<class FJsonObject>& InEnvelope,
	FString& OutCurrentUser
);

/**
 * Extracts the workspace's current branch (message.payload.current_branch) from an
 * `fxv status --format json` envelope. Returns false (leaving OutCurrentBranch empty) if the envelope
 * is malformed or the field is absent.
 */
bool ParseFlexVaultCurrentBranch(
	const TSharedPtr<class FJsonObject>& InEnvelope,
	FString& OutCurrentBranch
);

/**
 * Extracts payload object from standard FlexVault JSON envelope.
 */
bool TryGetFlexVaultEnvelopePayload(
	const TSharedPtr<class FJsonObject>& InEnvelope,
	TSharedPtr<class FJsonObject>& OutPayload
);

/**
 * Extracts head commit snapshot ID from status json envelope.
 */
bool ParseFlexVaultHeadCommitId(
	const TSharedPtr<class FJsonObject>& InEnvelope,
	FString& OutHeadCommitId
);

/**
 * Parses the JSON output of 'fxv branch list --format json' into branch info structures.
 */
bool ParseFlexVaultBranchList(
	const TArray<FString>& InBranchListOutputLines,
	TArray<FFlexVaultBranchInfo>& OutBranches,
	FSourceControlResultInfo& OutResultInfo
);

/**
 * Queries the list of branches via 'fxv branch list [--all] --format json'.
 */
bool QueryFlexVaultBranchList(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	bool bAll,
	TArray<FFlexVaultBranchInfo>& OutBranches,
	FSourceControlResultInfo& OutResultInfo,
	const FFlexVaultSourceControlCommand* InCancelCommand = nullptr
);

/**
 * Switches the active branch via 'fxv branch switch <branch> --format json'.
 */
bool RunFlexVaultBranchSwitch(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	const FString& InBranch,
	TArray<FString>& OutUpdatedFiles,
	TArray<FString>& OutConflictedFiles,
	FSourceControlResultInfo& OutResultInfo,
	const FFlexVaultSourceControlCommand* InCancelCommand = nullptr
);

/**
 * Checks whether the workspace already has a logged-in FlexVault user, required for `fxv publish`
 * to succeed (fxv-core PR #106). Runs a cheap `fxv status` query; does NOT attempt to log anyone in
 * itself - if nobody is logged in, fails with a message pointing at running `fxv login` from a
 * terminal, rather than letting the eventual `fxv publish` call fail with a less specific error.
 *
 * NOTE: as of fxv-core PR #106, `fxv login` records commit attribution only - there is no credential
 * verification yet. This function checks *who commits would be attributed to*, not authentication.
 */
bool EnsureFlexVaultLoggedIn(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	FSourceControlResultInfo& OutResultInfo,
	const FFlexVaultSourceControlCommand* InCancelCommand = nullptr,
	FString* OutCurrentUser = nullptr
);

/**
 * Extracts the workspace's remote configuration and broker auth state (v2.2+) from an
 * `fxv status --format json` envelope. Returns true if either `remote` or `auth` was present.
 */
bool ParseFlexVaultRemoteAndAuth(
	const TSharedPtr<class FJsonObject>& InEnvelope,
	FFlexVaultRemoteInfo& OutRemote,
	FFlexVaultAuthInfo& OutAuth
);

/**
 * Deserializes a FlexVault JSON envelope from CLI output lines, tolerating leading
 * non-JSON stderr lines (e.g. interactive device-code instructions before stdout JSON).
 */
bool TryExtractFlexVaultJsonEnvelope(
	const TArray<FString>& InOutputLines,
	TSharedPtr<class FJsonObject>& OutEnvelope
);

/**
 * Extracts a structured `broker-error` payload from CLI `--format json` output lines.
 * Returns true if the output contains a `broker-error` envelope.
 */
bool ParseFlexVaultBrokerError(
	const TArray<FString>& InOutputLines,
	FFlexVaultBrokerError& OutBrokerError
);

/**
 * Launches interactive browser login for a brokered workspace via `fxv login --format json --no-color`.
 * Safe to call from a background thread; pass InCancelToken to allow cancelling the process.
 */
bool RunFlexVaultBrokerLoginCommand(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	FSourceControlResultInfo& OutResultInfo,
	FString* OutErrorMessage = nullptr,
	FString* OutUsername = nullptr,
	FString* OutEmail = nullptr,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken = nullptr
);

/**
 * Logs in to the workspace as the given username via 'fxv login <InUsername> --format json'.
 * Returns true if login succeeded. If it failed, OutErrorMessage will contain the error details.
 */
bool RunFlexVaultLoginCommand(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	const FString& InUsername,
	FSourceControlResultInfo& OutResultInfo,
	FString* OutErrorMessage = nullptr
);

/**
 * Parses the JSON output of 'fxv history' into commit metadata structures.
 */
bool ParseFlexVaultHistory(
	const TArray<FString>& InHistoryOutputLines,
	TArray<FFlexVaultCommitMeta>& OutCommits,
	FSourceControlResultInfo& OutResultInfo
);

/**
 * Builds the 'fxv changeinfo'-compatible revision spec ("ChangeId") for a commit, e.g. "main.8",
 * "main.8.2" for a draft parented on published revision 8, or "main.-.2" for a draft with no
 * published parent on its branch (the CLI's literal syntax for that state). Returns an empty
 * string for a draft commit with no DraftRevision set (nothing to query).
 */
FString BuildFlexVaultChangeId(const FFlexVaultCommitMeta& InCommit);

/**
 * Returns true if the revision spec represents a draft revision (e.g. "main.5.1" or "main.-.1").
 */
bool IsFlexVaultDraftRevisionSpec(const FString& InRevisionSpec);

/**
 * Formats an author alias (username) from the structured author_details JSON object.
 */
FString FormatFlexVaultAuthorAlias(const TSharedPtr<FJsonObject>& InAuthorDetails);

/**
 * Formats an author string matching 'fxv history' output from the structured author_details JSON object.
 */
FString FormatFlexVaultAuthor(const TSharedPtr<FJsonObject>& InAuthorDetails);

/**
 * Parses the JSON output lines of 'fxv changeinfo --format json' for a specific commit and groups them by file path.
 */
bool ParseFlexVaultChangeInfo(
	const TArray<FString>& InChangeInfoOutputLines,
	const FFlexVaultCommitMeta& InCommit,
	const FString& InChangeId,
	TMap<FString, TArray<FFlexVaultRevisionDetail>>& OutFileRevisionMap
);

/**
 * Helper to compute clean Unix-style workspace relative path.
 */
FString GetRelativeWorkspacePath(const FString& InFile, const FString& InWorkspacePath);

/**
 * Creates and populates an FFlexVaultSourceControlRevision instance from a revision detail.
 */
TSharedRef<class FFlexVaultSourceControlRevision, ESPMode::ThreadSafe> CreateFlexVaultRevision(
	const FFlexVaultRevisionDetail& InDetail,
	class FFlexVaultSourceControlProvider& InProvider,
	const FString& InFileName
);

/**
 * Queries the full commit history and details for each commit, populating the file revision map.
 */
bool QueryFlexVaultFileHistoryDetails(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	TMap<FString, TArray<FFlexVaultRevisionDetail>>& OutFileRevisionMap,
	FSourceControlResultInfo& OutResultInfo,
	const FFlexVaultSourceControlCommand* InCancelCommand = nullptr
);

/**
 * Parses a structured JSON error envelope emitted by the CLI under --format json,
 * or falls back to non-empty raw text lines if not a JSON error.
 */
bool ParseFlexVaultErrorMessage(
	const TArray<FString>& InOutputLines,
	FString& OutErrorMessage
);

/**
 * Inspects an error string to determine if it indicates a workspace or repository format version incompatibility.
 */
bool IsFlexVaultFormatIncompatibilityError(const FString& InErrorMessage);

/**
 * True when fxv refused a repository that `fxv repo upgrade` can bring to the current format (exit code 96),
 * as opposed to a format that must be recreated.
 */
bool IsFlexVaultRepositoryUpgradeRequired(int32 InExitCode, const FString& InErrorMessage);

/**
 * Result data from a successful 'fxv fetch' command.
 */
struct FFlexVaultFetchResult
{
	int64 BytesDownloaded = 0;
	TArray<FString> RepairedFiles;
};

/**
 * Builds the CLI args for 'fxv fetch [--repair]', shared between runner and tests.
 */
TArray<FString> BuildFlexVaultFetchArgs(bool bRepair = false);

/**
 * Parses the JSON output of 'fxv fetch --format json'.
 */
bool ParseFlexVaultFetch(
	const TArray<FString>& InFetchOutputLines,
	FFlexVaultFetchResult& OutFetchResult,
	FSourceControlResultInfo& OutResultInfo
);

/**
 * Runs 'fxv fetch [--repair] --format json' to pull remote metadata.
 * On failure, OutReturnCode and OutBrokerError (when given) receive the CLI exit code and any
 * structured broker error, so callers can tell sign-in and upgrade errors from network errors.
 */
bool RunFlexVaultFetch(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	FFlexVaultFetchResult& OutFetchResult,
	FSourceControlResultInfo& OutResultInfo,
	bool bRepair = false,
	const FFlexVaultSourceControlCommand* InCancelCommand = nullptr,
	double InTimeoutSeconds = 60.0,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken = nullptr,
	int32* OutReturnCode = nullptr,
	TOptional<FFlexVaultBrokerError>* OutBrokerError = nullptr
);

/**
 * Builds the CLI args for 'fxv diff' to compare changes between target revision and current workspace.
 */
TArray<FString> BuildFlexVaultDiffArgs(const FString& InTargetRevision);

/**
 * Parses the changed file paths from 'fxv diff' human/summary output.
 */
bool ParseFlexVaultDiffChangedFiles(const TArray<FString>& InDiffOutputLines, TArray<FString>& OutChangedFiles);

/**
 * Checks if a given file path is a C++ source or project file (.h, .hpp, .inl, .cpp, .c, .cc, .cxx, .cs, .uproject, .uplugin).
 */
bool IsFlexVaultSourceCodeFile(const FString& InFilePath);

/**
 * Broker authentication status returned by `fxv login --status --format json`.
 */
struct FFlexVaultAuthStatusResult
{
	bool bAuthenticated = false;
	FString BrokerUrl;
	FString Email;
	FString Source;
};

/**
 * One tenant returned by `fxv tenant list --format json`.
 */
struct FFlexVaultTenantItem
{
	FString TenantId;
	FString Slug;
	FString Name;
	FString Role;
};

/**
 * One repository returned by `fxv repository list --tenant <slug> --format json`.
 */
struct FFlexVaultRepoItem
{
	FString RepoId;
	FString Name;
	FString Role;
	FString Uri;
};

/**
 * Runs `fxv login --status --format json` to query the current broker authentication state.
 */
bool RunFlexVaultAuthStatus(
	const FString& InBinaryPath,
	const FString& InWorkingDir,
	FFlexVaultAuthStatusResult& OutStatus,
	FString* OutErrorMessage = nullptr,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken = nullptr
);

/**
 * Runs `fxv tenant list --format json` to list organizations accessible to the signed-in account.
 */
bool RunFlexVaultTenantList(
	const FString& InBinaryPath,
	const FString& InWorkingDir,
	TArray<FFlexVaultTenantItem>& OutTenants,
	FString* OutErrorMessage = nullptr,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken = nullptr
);

/**
 * Runs `fxv repository list --tenant <InTenantSlug> --format json` to list repositories in a tenant.
 */
bool RunFlexVaultRepoList(
	const FString& InBinaryPath,
	const FString& InWorkingDir,
	const FString& InTenantSlug,
	TArray<FFlexVaultRepoItem>& OutRepos,
	FString* OutErrorMessage = nullptr,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken = nullptr
);

/**
 * Runs `fxv init` to initialize a workspace in InTargetPath, either linked to InRepoUri or local-only.
 */
bool RunFlexVaultInitWorkspace(
	const FString& InBinaryPath,
	const FString& InTargetPath,
	const FString& InRepoUri,
	bool bLocalOnly,
	FString* OutErrorMessage = nullptr,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken = nullptr
);

#if SOURCE_CONTROL_WITH_SLATE
struct FFlexVaultHistoryCommitItem;

/**
 * Updates the bSyncDisabled and DisabledReason flags for a list of commit items based on
 * code changes and the current workspace head revision.
 *
 * @param InCommits Array of commit items (sorted newest to oldest as displayed in History).
 * @param InCurrentHeadChangeId Change ID of the current workspace head (e.g. "main.6").
 * @param bCanCompileLocally True if local compiler or Live Coding is available, false for precompiled binary / non-engineer workflows.
 */
void UpdateFlexVaultHistorySyncDisabledStates(
	TArray<TSharedPtr<FFlexVaultHistoryCommitItem>>& InCommits,
	const FString& InCurrentHeadChangeId,
	bool bCanCompileLocally
);
#endif
