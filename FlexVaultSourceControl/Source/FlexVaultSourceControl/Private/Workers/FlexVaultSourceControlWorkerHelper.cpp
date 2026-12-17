// Copyright (c) 2025-2026 FlexVault Inc. All Rights Reserved.
#include "FlexVaultSourceControlWorkerHelper.h"
#include "FlexVaultSourceControlProvider.h"
#include "FlexVaultSourceControlCommand.h"
#include "FlexVaultSourceControlRevision.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformFileManager.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/App.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonReader.h"
#include "HttpModule.h"
#include "Interfaces/IHttpRequest.h"
#include "Interfaces/IHttpResponse.h"
#include "Async/Async.h"

#if SOURCE_CONTROL_WITH_SLATE
#include "Framework/Notifications/NotificationManager.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Framework/Application/SlateApplication.h"
#include "FlexVaultHistoryCommon.h"
#endif

#define LOCTEXT_NAMESPACE "FlexVaultSourceControl"

static FString EscapeCommandLineArg(const FString& InArg)
{
	// 1. Determine if the argument needs to be quoted.
	//    Under Windows command line parsing rules (CommandLineToArgvW), arguments containing
	//    spaces, tabs, newlines, vertical tabs, or double quotes must be enclosed in double quotes.
	//    Empty arguments must also be quoted so they are not omitted.
	bool bNeedsQuotes = InArg.IsEmpty() || InArg.Contains(TEXT(" ")) || InArg.Contains(TEXT("\t")) || InArg.Contains(TEXT("\n")) || InArg.Contains(TEXT("\v")) || InArg.Contains(TEXT("\""));
	if (!bNeedsQuotes)
	{
		return InArg;
	}

	// 2. Construct the quoted and escaped argument string.
	//    Windows command line escaping has unique rules for backslashes:
	//    - Backslashes are interpreted literally UNLESS they are followed by a double quote.
	//    - If backslashes are followed by a double quote, they must be doubled to escape themselves,
	//      so the quote can then be escaped as \" (yielding 2N + 1 backslashes overall).
	//    - Trailing backslashes before the closing quote must also be doubled so they don't escape the closing quote.
	//    To implement this cleanly, we do a single-pass scan keeping track of consecutive backslashes.
	FString Result = TEXT("\""); // Open the enclosing quote
	int32 BackslashCount = 0;

	for (int32 i = 0; i < InArg.Len(); ++i)
	{
		TCHAR Char = InArg[i];
		if (Char == '\\')
		{
			// Accumulate backslashes until we hit a character that determines their meaning
			BackslashCount++;
		}
		else if (Char == '\"')
		{
			// Double the accumulated backslashes because they precede a quote,
			// then write the escaped quote \" itself
			Result.Append(FString::ChrN(BackslashCount * 2, '\\'));
			Result.Append(TEXT("\\\""));
			BackslashCount = 0;
		}
		else
		{
			// Write accumulated backslashes literally because they do not precede a quote
			Result.Append(FString::ChrN(BackslashCount, '\\'));
			Result.AppendChar(Char);
			BackslashCount = 0;
		}
	}

	// Double any trailing backslashes so they do not escape the closing quote
	Result.Append(FString::ChrN(BackslashCount * 2, '\\'));
	Result.Append(TEXT("\"")); // Close the enclosing quote

	return Result;
}

static FString JoinCommandLineArgs(const TArray<FString>& InArgs)
{
	// Process each argument individually and escape it if necessary.
	TArray<FString> EscapedArgs;
	for (const FString& Arg : InArgs)
	{
		EscapedArgs.Add(EscapeCommandLineArg(Arg));
	}
	// Join all escaped arguments with spaces to form a single flat command line string.
	return FString::Join(EscapedArgs, TEXT(" "));
}

static bool LaunchProcessWithPipe(
	const FString& InBinaryPath,
	const FString& InEscapedArgs,
	const FString& InWorkspacePath,
	void*& OutPipeRead,
	void*& OutPipeWrite,
	FProcHandle& OutProcess,
	FSourceControlResultInfo& OutResultInfo
)
{
	OutPipeRead = nullptr;
	OutPipeWrite = nullptr;
	if (!FPlatformProcess::CreatePipe(OutPipeRead, OutPipeWrite))
	{
		OutResultInfo.ErrorMessages.Add(LOCTEXT("PipeCreateError", "Failed to create internal pipe for command execution"));
		UE_LOG(LogFlexVault, Error, TEXT("FlexVault: Failed to create internal pipe for command execution: %s %s"), *InBinaryPath, *InEscapedArgs);
		return false;
	}

	uint32 ProcessID = 0;
	OutProcess = FPlatformProcess::CreateProc(
		*InBinaryPath,
		*InEscapedArgs,
		false, // bLaunchDetached
		true,  // bLaunchHidden
		true,  // bLaunchReallyHidden
		&ProcessID,
		0,     // PriorityModifier
		*InWorkspacePath,
		OutPipeWrite, // PipeWriteChild
		nullptr       // PipeReadChild
	);

	if (!OutProcess.IsValid())
	{
		FPlatformProcess::ClosePipe(OutPipeRead, OutPipeWrite);
		OutPipeRead = nullptr;
		OutPipeWrite = nullptr;
		OutResultInfo.ErrorMessages.Add(FText::Format(LOCTEXT("ProcessLaunchError", "Failed to launch FlexVault SCM executable: {0}"), FText::FromString(InBinaryPath)));
		UE_LOG(LogFlexVault, Error, TEXT("FlexVault: Failed to launch SCM executable: %s %s (Working Dir: %s)"), *InBinaryPath, *InEscapedArgs, *InWorkspacePath);
		return false;
	}

	return true;
}

TArray<FString> BuildFlexVaultSnapshotArgs(const FString& InDescription)
{
	return {
		TEXT("snapshot"),
		TEXT("-d"),
		InDescription,
		TEXT("--unattended"),
		TEXT("--no-color")
	};
}

FCriticalSection& GetFlexVaultSnapshotLock()
{
	static FCriticalSection SnapshotLock;
	return SnapshotLock;
}

FString FindFlexVaultWorkspaceRoot(const FString& StartDir)
{
	const FString BaseDir = StartDir.IsEmpty() ? FPaths::ProjectDir() : StartDir;
	FString Dir = FPaths::ConvertRelativePathToFull(BaseDir);
	FPaths::NormalizeDirectoryName(Dir);

	while (!Dir.IsEmpty())
	{
		if (IFileManager::Get().DirectoryExists(*FPaths::Combine(Dir, TEXT(".fxv_workspace"))))
		{
			return Dir + TEXT("/");
		}

		FString Parent = FPaths::GetPath(Dir);
		FPaths::NormalizeDirectoryName(Parent);
		if (Parent.IsEmpty() || Parent == Dir)
		{
			break;
		}
		Dir = Parent;
	}

	return FPaths::ConvertRelativePathToFull(BaseDir);
}

bool RunFlexVaultCommand(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	const TArray<FString>& InArgs,
	TArray<FString>& OutOutputLines,
	FSourceControlResultInfo& OutResultInfo,
	bool bIgnoreError,
	const FFlexVaultSourceControlCommand* InCancelCommand,
	double InTimeoutSeconds,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken,
	int32* OutReturnCode
)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(RunFlexVaultCommand);

	FString EscapedArgs = JoinCommandLineArgs(InArgs);
	UE_LOG(LogFlexVault, Verbose, TEXT("Initiating FlexVault SCM Command: %s %s (Working Dir: %s)"), *InBinaryPath, *EscapedArgs, *InWorkspacePath);
	double StartTime = FPlatformTime::Seconds();

	void* PipeRead = nullptr;
	void* PipeWrite = nullptr;
	FProcHandle Process;
	if (!LaunchProcessWithPipe(InBinaryPath, EscapedArgs, InWorkspacePath, PipeRead, PipeWrite, Process, OutResultInfo))
	{
		return false;
	}

	FString OutputString;
	bool bWasCanceled = false;
	while (FPlatformProcess::IsProcRunning(Process))
	{
		if ((InCancelCommand && InCancelCommand->IsCanceled()) || (InCancelToken.IsValid() && InCancelToken->Load()))
		{
			// Terminate the child process so the calling thread's wait for this command
			// (e.g. ExecuteSynchronousCommand's timeout or cancellation token) is honored promptly and the underlying
			// process is not left running/orphaned in the background.
			bWasCanceled = true;
			FPlatformProcess::TerminateProc(Process, true);
			break;
		}

		if (InTimeoutSeconds > 0.0 && (FPlatformTime::Seconds() - StartTime) > InTimeoutSeconds)
		{
			// No InCancelCommand to watch (an ad-hoc call outside the command queue) - apply our
			// own bound so a hung CLI process can't block this thread indefinitely.
			bWasCanceled = true;
			FPlatformProcess::TerminateProc(Process, true);
			break;
		}

		FString TempData = FPlatformProcess::ReadPipe(PipeRead);
		if (!TempData.IsEmpty())
		{
			OutputString.Append(TempData);
		}
		FPlatformProcess::Sleep(0.01f);
	}

	if (bWasCanceled)
	{
		// TerminateProc is not guaranteed to be synchronous; give the OS a bounded window to
		// finish tearing the process down before we ask for its exit code. The bound comes from
		// InCancelCommand, which snapshotted UFlexVaultSourceControlDeveloperSettings on the game
		// thread (see FFlexVaultSourceControlProvider::IssueCommand) - we must not read the settings
		// CDO here, since RunFlexVaultCommand runs on a thread pool worker thread.
		const double GracePeriodSeconds = InCancelCommand ? InCancelCommand->CommandCancelGracePeriodSeconds : 2.0;
		const double TerminateWaitStart = FPlatformTime::Seconds();
		while (FPlatformProcess::IsProcRunning(Process) && (FPlatformTime::Seconds() - TerminateWaitStart) < GracePeriodSeconds)
		{
			FPlatformProcess::Sleep(0.01f);
		}
	}

	FString TempData = FPlatformProcess::ReadPipe(PipeRead);
	while (!TempData.IsEmpty())
	{
		OutputString.Append(TempData);
		TempData = FPlatformProcess::ReadPipe(PipeRead);
	}

	int32 ReturnCode = 0;
	FPlatformProcess::GetProcReturnCode(Process, &ReturnCode);
	if (OutReturnCode != nullptr)
	{
		*OutReturnCode = ReturnCode;
	}
	FPlatformProcess::CloseProc(Process);
	FPlatformProcess::ClosePipe(PipeRead, PipeWrite);

	// Parse stdout lines
	OutputString.ParseIntoArray(OutOutputLines, TEXT("\n"), true);
	for (FString& Line : OutOutputLines)
	{
		Line.TrimStartAndEndInline();
	}

	if (bWasCanceled)
	{
		// Cancellation is not a normal CLI failure to be suppressed by bIgnoreError - the caller
		// explicitly requested this command stop, so always surface it.
		OutResultInfo.ErrorMessages.Add(LOCTEXT("FlexVaultCommandCanceled", "FlexVault CLI command was canceled (timed out)."));
	}
	else if (ReturnCode != 0 && !bIgnoreError)
	{
		OutResultInfo.ErrorMessages.Add(FText::Format(LOCTEXT("FlexVaultCommandError", "FlexVault CLI command failed with exit code: {0}"), FText::AsNumber(ReturnCode)));
		FString ParsedError;
		if (ParseFlexVaultErrorMessage(OutOutputLines, ParsedError))
		{
			OutResultInfo.ErrorMessages.Add(FText::FromString(ParsedError));
		}
		else
		{
			for (const FString& Line : OutOutputLines)
			{
				if (!Line.IsEmpty())
				{
					OutResultInfo.ErrorMessages.Add(FText::FromString(Line));
				}
			}
		}
	}

	if (ReturnCode != 0 || !LogFlexVault.IsSuppressed(ELogVerbosity::Verbose))
	{
		double ElapsedTime = FPlatformTime::Seconds() - StartTime;

		// Build atomic log block
		FString LogBlock;
		LogBlock.Appendf(TEXT("================================================================\n"));
		LogBlock.Appendf(TEXT("FlexVault SCM CLI Command Execution Report:\n"));
		LogBlock.Appendf(TEXT("  Command:        %s %s\n"), *InBinaryPath, *EscapedArgs);
		LogBlock.Appendf(TEXT("  Working Dir:    %s\n"), *InWorkspacePath);
		LogBlock.Appendf(TEXT("  Execution Time: %.4f seconds\n"), ElapsedTime);
		LogBlock.Appendf(TEXT("  Exit Code:      %d\n"), ReturnCode);
		LogBlock.Appendf(TEXT("  Status:         %s\n"), ReturnCode == 0 ? TEXT("SUCCESS") : TEXT("FAILED"));

		if (OutOutputLines.Num() > 0)
		{
			LogBlock.Appendf(TEXT("  Stdout Output (%d lines):\n"), OutOutputLines.Num());
			for (const FString& Line : OutOutputLines)
			{
				LogBlock.Appendf(TEXT("    %s\n"), *Line);
			}
		}
		else
		{
			LogBlock.Append(TEXT("  Stdout Output:  [Empty]\n"));
		}

		if (OutResultInfo.ErrorMessages.Num() > 0)
		{
			LogBlock.Appendf(TEXT("  Errors/Warnings:\n"));
			for (const FText& Err : OutResultInfo.ErrorMessages)
			{
				LogBlock.Appendf(TEXT("    %s\n"), *Err.ToString());
			}
		}
		LogBlock.Appendf(TEXT("================================================================"));

		if (!bWasCanceled && (ReturnCode == 0 || bIgnoreError))
		{
			UE_LOG(LogFlexVault, Verbose, TEXT("\n%s"), *LogBlock);
		}
		else
		{
			UE_LOG(LogFlexVault, Error, TEXT("\n%s"), *LogBlock);
		}
	}

	// A canceled command is always a failure, regardless of the exit code the OS reports for a
	// forcibly-terminated process (which may not be reliably retrievable at all).
	return !bWasCanceled && ReturnCode == 0;
}

bool RunFlexVaultCatCommand(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	const FString& InRelativePath,
	const FString& InRevision,
	const FString& InDestinationPath,
	FSourceControlResultInfo& OutResultInfo
)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(RunFlexVaultCatCommand);

	// This blocks the calling thread (typically the game thread, since ISourceControlRevision::Get()
	// is invoked synchronously) with no timeout and no cancellation, matching how the built-in
	// Perforce/Git source control plugins implement revision Get(). 'fxv cat' can in principle need to
	// fetch a published object that isn't cached locally, which is a slower/network-bound path than a
	// typical local git/P4-cache read - if that turns out to hang in practice, revisit with a timeout.

	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	TUniquePtr<IFileHandle> FileHandle(PlatformFile.OpenWrite(*InDestinationPath));
	if (!FileHandle.IsValid())
	{
		OutResultInfo.ErrorMessages.Add(FText::Format(
			LOCTEXT("CatFileOpenError", "Failed to open destination file for writing: {0}"),
			FText::FromString(InDestinationPath)
		));
		UE_LOG(LogFlexVault, Error, TEXT("FlexVault: Failed to open destination file for writing: %s"), *InDestinationPath);
		return false;
	}

	TArray<FString> Args = { TEXT("cat"), InRelativePath, TEXT("-r"), InRevision };
	FString EscapedArgs = JoinCommandLineArgs(Args);
	UE_LOG(LogFlexVault, Verbose, TEXT("Initiating FlexVault SCM Command: %s %s (Working Dir: %s)"), *InBinaryPath, *EscapedArgs, *InWorkspacePath);
	double StartTime = FPlatformTime::Seconds();

	void* PipeRead = nullptr;
	void* PipeWrite = nullptr;
	FProcHandle Process;
	if (!LaunchProcessWithPipe(InBinaryPath, EscapedArgs, InWorkspacePath, PipeRead, PipeWrite, Process, OutResultInfo))
	{
		FileHandle.Reset();
		PlatformFile.DeleteFile(*InDestinationPath);
		return false;
	}

	int64 TotalBytesWritten = 0;
	TArray<uint8> Chunk;
	while (FPlatformProcess::IsProcRunning(Process))
	{
		bool bReadAnyData = false;
		while (FPlatformProcess::ReadPipeToArray(PipeRead, Chunk) && Chunk.Num() > 0)
		{
			FileHandle->Write(Chunk.GetData(), Chunk.Num());
			TotalBytesWritten += Chunk.Num();
			bReadAnyData = true;
		}

		if (!bReadAnyData)
		{
			FPlatformProcess::Sleep(0.001f);
		}
	}

	// Drain any remaining data after the process exits.
	while (FPlatformProcess::ReadPipeToArray(PipeRead, Chunk) && Chunk.Num() > 0)
	{
		FileHandle->Write(Chunk.GetData(), Chunk.Num());
		TotalBytesWritten += Chunk.Num();
	}

	int32 ReturnCode = 0;
	FPlatformProcess::GetProcReturnCode(Process, &ReturnCode);
	FPlatformProcess::CloseProc(Process);
	FPlatformProcess::ClosePipe(PipeRead, PipeWrite);

	// Close the file handle so the file is flushed and accessible on disk.
	FileHandle.Reset();

	double ElapsedTime = FPlatformTime::Seconds() - StartTime;

	if (ReturnCode != 0)
	{
		// cat writes nothing to stdout before it has confirmed the file is readable, so a non-zero
		// exit means the destination file holds the CLI's UTF-8 error text rather than partial binary content -
		// safe to decode, surface as a message, and clean up the failed destination file.
		FString ErrorText;
		FFileHelper::LoadFileToString(ErrorText, *InDestinationPath);
		ErrorText.TrimStartAndEndInline();

		PlatformFile.DeleteFile(*InDestinationPath);

		OutResultInfo.ErrorMessages.Add(FText::Format(
			LOCTEXT("CatCommandError", "FlexVault 'cat' command failed with exit code {0}: {1}"),
			FText::AsNumber(ReturnCode),
			FText::FromString(ErrorText)
		));
		UE_LOG(LogFlexVault, Error, TEXT("FlexVault SCM Command Failed (cat): %s %s (Working Dir: %s, %.4fs) - %s"),
			*InBinaryPath, *EscapedArgs, *InWorkspacePath, ElapsedTime, *ErrorText);
		return false;
	}

	UE_LOG(LogFlexVault, Verbose, TEXT("FlexVault SCM Command Succeeded (cat): %s %s (Working Dir: %s, %.4fs, %lld bytes written to %s)"),
		*InBinaryPath, *EscapedArgs, *InWorkspacePath, ElapsedTime, TotalBytesWritten, *InDestinationPath);
	return true;
}

TArray<FString> BuildFlexVaultIntegrationRegisterArgs(const FFlexVaultIntegrationRegisterOptions& InOptions)
{
	TArray<FString> Args;
	Args.Add(TEXT("integration"));
	Args.Add(TEXT("register"));
	Args.Add(TEXT("--name"));
	Args.Add(TEXT("unreal"));
	if (!InOptions.PluginVersion.IsEmpty() && InOptions.PluginVersion != TEXT("Unknown"))
	{
		Args.Add(TEXT("--plugin-version"));
		Args.Add(InOptions.PluginVersion);
	}
	if (!InOptions.MinVersion.IsEmpty())
	{
		Args.Add(TEXT("--min"));
		Args.Add(InOptions.MinVersion);
	}
	if (!InOptions.MaxVersion.IsEmpty())
	{
		Args.Add(TEXT("--max-version"));
		Args.Add(InOptions.MaxVersion);
	}
	Args.Add(TEXT("--workspace"));
	Args.Add(InOptions.Workspace);
	Args.Add(TEXT("--unattended"));
	Args.Add(TEXT("--no-color"));
	return Args;
}

bool RunFlexVaultIntegrationRegister(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	const FFlexVaultIntegrationRegisterOptions& InOptions,
	FSourceControlResultInfo& OutResultInfo,
	const FFlexVaultSourceControlCommand* InCancelCommand
)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(RunFlexVaultIntegrationRegister);

	const TArray<FString> Args = BuildFlexVaultIntegrationRegisterArgs(InOptions);
	TArray<FString> OutputLines;

	// Registration is best-effort and non-fatal: callers log failures rather than surfacing them to the user.
	const bool bSucceeded = RunFlexVaultCommand(
		InBinaryPath,
		InWorkspacePath,
		Args,
		OutputLines,
		OutResultInfo,
		/*bIgnoreError=*/true,
		InCancelCommand
	);

	if (bSucceeded)
	{
		UE_LOG(LogFlexVault, Log, TEXT("Registered unreal integration for workspace %s."), *InOptions.Workspace);
	}
	else
	{
		FString ErrorMessage;
		if (!ParseFlexVaultErrorMessage(OutputLines, ErrorMessage))
		{
			ErrorMessage = OutputLines.Num() > 0 ? FString::Join(OutputLines, TEXT(" ")) : TEXT("Unknown error");
		}
		UE_LOG(LogFlexVault, Warning, TEXT("Integration registration failed (non-fatal): %s"), *ErrorMessage);
	}

	return bSucceeded;
}

namespace
{
	struct FFlexVaultCliVersion
	{
		int32 Major = 0;
		int32 Minor = 0;
		int32 Patch = 0;

		static bool TryParse(const FString& InVersionStr, FFlexVaultCliVersion& OutVersion)
		{
			TArray<FString> Parts;
			InVersionStr.ParseIntoArray(Parts, TEXT("."), false);
			if (Parts.Num() < 2 || Parts.Num() > 3)
			{
				return false;
			}

			if (!FCString::IsNumeric(*Parts[0]) || !FCString::IsNumeric(*Parts[1]))
			{
				return false;
			}

			OutVersion.Major = FCString::Atoi(*Parts[0]);
			OutVersion.Minor = FCString::Atoi(*Parts[1]);

			if (Parts.Num() >= 3)
			{
				FString PatchStr = Parts[2];
				int32 DashIdx = INDEX_NONE;
				if (PatchStr.FindChar(TEXT('-'), DashIdx))
				{
					PatchStr = PatchStr.Left(DashIdx);
				}
				int32 PlusIdx = INDEX_NONE;
				if (PatchStr.FindChar(TEXT('+'), PlusIdx))
				{
					PatchStr = PatchStr.Left(PlusIdx);
				}

				if (!FCString::IsNumeric(*PatchStr))
				{
					return false;
				}

				OutVersion.Patch = FCString::Atoi(*PatchStr);
			}
			else
			{
				OutVersion.Patch = 0;
			}

			return true;
		}
	};

	bool operator<(const FFlexVaultCliVersion& A, const FFlexVaultCliVersion& B)
	{
		if (A.Major != B.Major) return A.Major < B.Major;
		if (A.Minor != B.Minor) return A.Minor < B.Minor;
		return A.Patch < B.Patch;
	}
}

bool CheckFlexVaultVersion(
	const TSharedPtr<FJsonObject>& InEnvelope,
	FSourceControlResultInfo& OutResultInfo,
	FString* OutCliVersion
)
{
	if (!InEnvelope.IsValid())
	{
		const FText Error = LOCTEXT("ConnectInvalidEnvelope", "FlexVault: Invalid JSON envelope passed to version check");
		OutResultInfo.ErrorMessages.Add(Error);
		UE_LOG(LogFlexVault, Error, TEXT("FlexVault: %s"), *Error.ToString());
		return false;
	}

	// Parse program metadata version and verify it falls within the plugin's pinned compatible range.
	const TSharedPtr<FJsonObject>* ProgramObj = nullptr;
	FString CliVersionStr;
	if (!InEnvelope->TryGetObjectField(TEXT("program"), ProgramObj) ||
		!(*ProgramObj)->TryGetStringField(TEXT("version"), CliVersionStr))
	{
		const FText Error = LOCTEXT("ConnectMissingVersion", "FlexVault: Unable to determine CLI version from status output (missing program.version).");
		OutResultInfo.ErrorMessages.Add(Error);
		UE_LOG(LogFlexVault, Error, TEXT("FlexVault: %s"), *Error.ToString());
		return false;
	}

	FFlexVaultCliVersion CliVersion;
	if (!FFlexVaultCliVersion::TryParse(CliVersionStr, CliVersion))
	{
		const FText Error = FText::Format(
			LOCTEXT("ConnectInvalidVersion", "Invalid FlexVault CLI version string '{0}'."),
			FText::FromString(CliVersionStr)
		);
		OutResultInfo.ErrorMessages.Add(Error);
		UE_LOG(LogFlexVault, Error, TEXT("FlexVault: %s"), *Error.ToString());
		return false;
	}

	const FFlexVaultCliVersion MinVersion{ FlexVaultCliCompatibility::MinMajor, FlexVaultCliCompatibility::MinMinor, FlexVaultCliCompatibility::MinPatch };
	const FFlexVaultCliVersion MaxVersion{ FlexVaultCliCompatibility::MaxMajor, FlexVaultCliCompatibility::MaxMinor, FlexVaultCliCompatibility::MaxPatch };

	// [MinVersion, MaxVersion) - MinVersion inclusive, MaxVersion exclusive.
	if (CliVersion < MinVersion || !(CliVersion < MaxVersion))
	{
		const FText Error = FText::Format(
			LOCTEXT("ConnectVersionMismatch", "Incompatible FlexVault CLI version '{0}'. This plugin supports fxv-core >= {1}.{2}.{3}, < {4}.{5}.{6}."),
			FText::FromString(CliVersionStr),
			FText::AsNumber(MinVersion.Major), FText::AsNumber(MinVersion.Minor), FText::AsNumber(MinVersion.Patch),
			FText::AsNumber(MaxVersion.Major), FText::AsNumber(MaxVersion.Minor), FText::AsNumber(MaxVersion.Patch)
		);
		OutResultInfo.ErrorMessages.Add(Error);
		UE_LOG(LogFlexVault, Error, TEXT("FlexVault: %s"), *Error.ToString());
		return false;
	}

	if (OutCliVersion != nullptr)
	{
		*OutCliVersion = CliVersionStr;
	}

	return true;
}

bool ParseFlexVaultVersionManifest(
	const FString& InJsonText,
	const FString& InCurrentPluginVersion,
	const FString& InCurrentCliVersion,
	FString& OutNewVersion,
	FString& OutCliRange
)
{
	OutNewVersion.Reset();
	OutCliRange.Reset();

	if (InJsonText.IsEmpty())
	{
		return false;
	}

	TSharedPtr<FJsonObject> RootObject;
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(InJsonText);
	if (!FJsonSerializer::Deserialize(Reader, RootObject) || !RootObject.IsValid())
	{
		return false;
	}

	FString RemoteVerStr;
	if (!RootObject->TryGetStringField(TEXT("plugin_version"), RemoteVerStr) || RemoteVerStr.IsEmpty())
	{
		return false;
	}

	FFlexVaultCliVersion RemoteVer;
	if (!FFlexVaultCliVersion::TryParse(RemoteVerStr, RemoteVer))
	{
		return false;
	}

	FFlexVaultCliVersion CurrentVer;
	if (!FFlexVaultCliVersion::TryParse(InCurrentPluginVersion, CurrentVer))
	{
		return false;
	}

	// Remote plugin version must be strictly newer than current plugin version
	if (!(CurrentVer < RemoteVer))
	{
		return false;
	}

	// If the manifest specifies CLI compatibility bounds, verify the user's current CLI satisfies them
	const TSharedPtr<FJsonObject>* CompatObj = nullptr;
	if (RootObject->TryGetObjectField(TEXT("cli_compatibility"), CompatObj) && CompatObj && (*CompatObj).IsValid())
	{
		FString MinStr, MaxStr;
		if ((*CompatObj)->TryGetStringField(TEXT("min"), MinStr) && (*CompatObj)->TryGetStringField(TEXT("max"), MaxStr))
		{
			OutCliRange = FString::Printf(TEXT(">= %s, < %s"), *MinStr, *MaxStr);

			if (!InCurrentCliVersion.IsEmpty())
			{
				FFlexVaultCliVersion CurrentCli;
				FFlexVaultCliVersion CompatMin;
				FFlexVaultCliVersion CompatMax;

				if (!FFlexVaultCliVersion::TryParse(InCurrentCliVersion, CurrentCli) ||
					!FFlexVaultCliVersion::TryParse(MinStr, CompatMin) ||
					!FFlexVaultCliVersion::TryParse(MaxStr, CompatMax))
				{
					OutCliRange.Reset();
					return false;
				}

				// The user's CLI must satisfy: CompatMin <= CurrentCli < CompatMax
				if (CurrentCli < CompatMin || !(CurrentCli < CompatMax))
				{
					OutCliRange.Reset();
					return false;
				}
			}
		}
	}

	OutNewVersion = RemoteVerStr;
	return true;
}

void CheckForRemotePluginUpdateAsync(
	const FString& InCurrentPluginVersion,
	const FString& InCurrentCliVersion
)
{
	static bool bHasChecked = false;
	if (bHasChecked)
	{
		return;
	}
	bHasChecked = true;

	const FString Url = FlexVaultCliCompatibility::GetRemoteVersionJsonUrl();
	TSharedRef<IHttpRequest, ESPMode::ThreadSafe> Request = FHttpModule::Get().CreateRequest();
	Request->SetURL(Url);
	Request->SetVerb(TEXT("GET"));
	Request->SetTimeout(10.0f);

	Request->OnProcessRequestComplete().BindLambda(
		[InCurrentPluginVersion, InCurrentCliVersion](FHttpRequestPtr Request, FHttpResponsePtr Response, bool bConnectedSuccessfully)
		{
			if (!bConnectedSuccessfully || !Response.IsValid() || Response->GetResponseCode() != 200)
			{
				return;
			}

			const FString JsonText = Response->GetContentAsString();
			FString NewVersion;
			FString CliRange;
			if (ParseFlexVaultVersionManifest(JsonText, InCurrentPluginVersion, InCurrentCliVersion, NewVersion, CliRange))
			{
				const FString CliRangeNotice = CliRange.IsEmpty() ? FString() : FString::Printf(TEXT(" (supports fxv CLI %s)"), *CliRange);
				UE_LOG(LogFlexVault, Warning, TEXT("FlexVault SCM: A newer plugin version (v%s) is available%s. For update instructions, see: %s"),
					*NewVersion, *CliRangeNotice, FlexVaultCliCompatibility::GetPluginUpdateDocsUrl());

#if SOURCE_CONTROL_WITH_SLATE
				if (!FApp::IsUnattended() && !GIsAutomationTesting && !IsRunningCommandlet() && FApp::CanEverRender())
				{
					Async(EAsyncExecution::TaskGraphMainThread, [NewVersion, CliRangeNotice]()
					{
						if (!FSlateApplication::IsInitialized() || FApp::IsUnattended() || GIsAutomationTesting)
						{
							return;
						}

						FNotificationInfo Info(FText::Format(
							LOCTEXT("FlexVaultUpdateAvailableTitle", "FlexVault: Plugin v{0} is available"),
							FText::FromString(NewVersion)));
						if (!CliRangeNotice.IsEmpty())
						{
							Info.SubText = FText::FromString(CliRangeNotice.TrimStartAndEnd());
						}
						Info.ExpireDuration = 8.0f;
						Info.bFireAndForget = true;
						Info.bUseThrobber = false;
						Info.bUseSuccessFailIcons = false;
						Info.HyperlinkText = LOCTEXT("FlexVaultViewUpdateGuide", "View Update Guide");
						Info.Hyperlink = FSimpleDelegate::CreateLambda([]()
						{
							FPlatformProcess::LaunchURL(FlexVaultCliCompatibility::GetPluginUpdateDocsUrl(), nullptr, nullptr);
						});
						FSlateNotificationManager::Get().AddNotification(Info);
					});
				}
#endif
			}
		}
	);

	Request->ProcessRequest();
}

/**
 * Unwraps the `message.payload` object shared by all FlexVault CLI JSON envelopes.
 */
bool TryGetFlexVaultEnvelopePayload(
	const TSharedPtr<FJsonObject>& InEnvelope,
	TSharedPtr<FJsonObject>& OutPayload
)
{
	if (!InEnvelope.IsValid())
	{
		return false;
	}

	const TSharedPtr<FJsonObject>* MessageObj = nullptr;
	if (!InEnvelope->TryGetObjectField(TEXT("message"), MessageObj) || !MessageObj->IsValid())
	{
		return false;
	}

	const TSharedPtr<FJsonObject>* PayloadObj = nullptr;
	if (!(*MessageObj)->TryGetObjectField(TEXT("payload"), PayloadObj) || !PayloadObj->IsValid())
	{
		return false;
	}

	OutPayload = *PayloadObj;
	return true;
}

bool ParseFlexVaultCurrentUser(
	const TSharedPtr<FJsonObject>& InEnvelope,
	FString& OutCurrentUser
)
{
	OutCurrentUser.Empty();

	TSharedPtr<FJsonObject> PayloadObj;
	if (!TryGetFlexVaultEnvelopePayload(InEnvelope, PayloadObj))
	{
		return false;
	}

	return PayloadObj->TryGetStringField(TEXT("current_user"), OutCurrentUser);
}

bool ParseFlexVaultCurrentBranch(
	const TSharedPtr<FJsonObject>& InEnvelope,
	FString& OutCurrentBranch
)
{
	OutCurrentBranch.Empty();

	TSharedPtr<FJsonObject> PayloadObj;
	if (!TryGetFlexVaultEnvelopePayload(InEnvelope, PayloadObj))
	{
		return false;
	}
	return PayloadObj->TryGetStringField(TEXT("current_branch"), OutCurrentBranch);
}

bool ParseFlexVaultHeadCommitId(
	const TSharedPtr<FJsonObject>& InEnvelope,
	FString& OutHeadCommitId
)
{
	OutHeadCommitId.Empty();

	TSharedPtr<FJsonObject> PayloadObj;
	if (!TryGetFlexVaultEnvelopePayload(InEnvelope, PayloadObj))
	{
		return false;
	}

	FString CurrentBranch;
	PayloadObj->TryGetStringField(TEXT("current_branch"), CurrentBranch);

	const TSharedPtr<FJsonObject>* HeadCommitObj = nullptr;
	const bool bHasHeadCommit = PayloadObj->TryGetObjectField(TEXT("head_commit"), HeadCommitObj) && HeadCommitObj && (*HeadCommitObj).IsValid();

	// 1. Check local draft snapshot if it has an actual draft revision (> 0)
	if (bHasHeadCommit)
	{
		const TSharedPtr<FJsonObject>* LocalSnapshotObj = nullptr;
		if ((*HeadCommitObj)->TryGetObjectField(TEXT("local_snapshot"), LocalSnapshotObj) && LocalSnapshotObj && LocalSnapshotObj->IsValid())
		{
			const TSharedPtr<FJsonObject>* CommitObj = nullptr;
			if ((*LocalSnapshotObj)->TryGetObjectField(TEXT("commit"), CommitObj) && CommitObj && (*CommitObj).IsValid())
			{
				uint64 DraftRev = 0;
				if ((*CommitObj)->TryGetNumberField(TEXT("draft_revision"), DraftRev) && DraftRev > 0)
				{
					FFlexVaultCommitMeta Meta;
					(*CommitObj)->TryGetStringField(TEXT("branch"), Meta.Branch);
					if (Meta.Branch.IsEmpty())
					{
						Meta.Branch = CurrentBranch;
					}
					(*CommitObj)->TryGetStringField(TEXT("type"), Meta.CommitType);
					Meta.DraftRevision = DraftRev;
					uint64 PubRev = 0;
					if ((*CommitObj)->TryGetNumberField(TEXT("revision"), PubRev))
					{
						Meta.PublishedRevision = PubRev;
					}
					OutHeadCommitId = BuildFlexVaultChangeId(Meta);
					if (!OutHeadCommitId.IsEmpty())
					{
						return true;
					}
				}
			}
		}
	}

	// 2. Check sync_status for the currently synced published revision (e.g. when synced to an older revision)
	const TSharedPtr<FJsonObject>* SyncStatusObj = nullptr;
	if (PayloadObj->TryGetObjectField(TEXT("sync_status"), SyncStatusObj) && SyncStatusObj && (*SyncStatusObj).IsValid())
	{
		uint64 SyncedRev = 0;
		if ((*SyncStatusObj)->TryGetNumberField(TEXT("synced_revision"), SyncedRev))
		{
			const FString Branch = !CurrentBranch.IsEmpty() ? CurrentBranch : TEXT("main");
			OutHeadCommitId = FString::Printf(TEXT("%s.%llu"), *Branch, SyncedRev);
			return true;
		}
	}

	// 3. Check local_snapshot for the base published revision if draft_revision == 0
	if (bHasHeadCommit)
	{
		const TSharedPtr<FJsonObject>* LocalSnapshotObj = nullptr;
		if ((*HeadCommitObj)->TryGetObjectField(TEXT("local_snapshot"), LocalSnapshotObj) && LocalSnapshotObj && LocalSnapshotObj->IsValid())
		{
			const TSharedPtr<FJsonObject>* CommitObj = nullptr;
			if ((*LocalSnapshotObj)->TryGetObjectField(TEXT("commit"), CommitObj) && CommitObj && (*CommitObj).IsValid())
			{
				uint64 PubRev = 0;
				if ((*CommitObj)->TryGetNumberField(TEXT("revision"), PubRev))
				{
					FString Branch;
					(*CommitObj)->TryGetStringField(TEXT("branch"), Branch);
					if (Branch.IsEmpty())
					{
						Branch = CurrentBranch;
					}
					if (Branch.IsEmpty())
					{
						Branch = TEXT("main");
					}
					OutHeadCommitId = FString::Printf(TEXT("%s.%llu"), *Branch, PubRev);
					return true;
				}
			}
		}
	}

	// 4. Otherwise fall back to published_head
	if (bHasHeadCommit)
	{
		const TSharedPtr<FJsonObject>* PublishedHeadObj = nullptr;
		if ((*HeadCommitObj)->TryGetObjectField(TEXT("published_head"), PublishedHeadObj) && PublishedHeadObj && PublishedHeadObj->IsValid())
		{
			const TSharedPtr<FJsonObject>* CommitObj = nullptr;
			if ((*PublishedHeadObj)->TryGetObjectField(TEXT("commit"), CommitObj) && CommitObj && (*CommitObj).IsValid())
			{
				FFlexVaultCommitMeta Meta;
				(*CommitObj)->TryGetStringField(TEXT("branch"), Meta.Branch);
				if (Meta.Branch.IsEmpty())
				{
					Meta.Branch = CurrentBranch;
				}
				(*CommitObj)->TryGetStringField(TEXT("type"), Meta.CommitType);
				uint64 PubRev = 0;
				if ((*CommitObj)->TryGetNumberField(TEXT("revision"), PubRev))
				{
					Meta.PublishedRevision = PubRev;
				}
				OutHeadCommitId = BuildFlexVaultChangeId(Meta);
				if (!OutHeadCommitId.IsEmpty())
				{
					return true;
				}
			}
		}
	}

	return false;
}

bool ParseFlexVaultBranchList(
	const TArray<FString>& InBranchListOutputLines,
	TArray<FFlexVaultBranchInfo>& OutBranches,
	FSourceControlResultInfo& OutResultInfo
)
{
	FString OutputString = FString::Join(InBranchListOutputLines, TEXT("\n"));
	TSharedPtr<FJsonObject> JsonEnvelope;
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(OutputString);
	if (!FJsonSerializer::Deserialize(Reader, JsonEnvelope) || !JsonEnvelope.IsValid())
	{
		OutResultInfo.ErrorMessages.Add(
			LOCTEXT("BranchListJsonError", "FlexVault: Failed to parse branch list JSON output.")
		);
		return false;
	}

	TSharedPtr<FJsonObject> PayloadObj;
	if (!TryGetFlexVaultEnvelopePayload(JsonEnvelope, PayloadObj))
	{
		OutResultInfo.ErrorMessages.Add(
			LOCTEXT("BranchListPayloadError", "FlexVault: Branch list JSON envelope is missing 'message.payload'.")
		);
		return false;
	}

	const TArray<TSharedPtr<FJsonValue>>* BranchesArray = nullptr;
	if (PayloadObj->TryGetArrayField(TEXT("branches"), BranchesArray) && BranchesArray != nullptr)
	{
		for (const TSharedPtr<FJsonValue>& BranchVal : *BranchesArray)
		{
			TSharedPtr<FJsonObject> BranchObj = BranchVal->AsObject();
			if (BranchObj.IsValid())
			{
				FFlexVaultBranchInfo Info;
				BranchObj->TryGetStringField(TEXT("branch"), Info.Branch);
				BranchObj->TryGetStringField(TEXT("branch_unique_id"), Info.BranchUniqueId);
				BranchObj->TryGetStringField(TEXT("branch_type"), Info.BranchType);
				BranchObj->TryGetStringField(TEXT("owner"), Info.Owner);
				BranchObj->TryGetStringField(TEXT("published_head"), Info.PublishedHead);
				BranchObj->TryGetStringField(TEXT("draft_head"), Info.DraftHead);
				BranchObj->TryGetBoolField(TEXT("local_only"), Info.bLocalOnly);
				BranchObj->TryGetBoolField(TEXT("retired"), Info.bRetired);

				OutBranches.Add(Info);
			}
		}
	}

	return true;
}

bool QueryFlexVaultBranchList(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	bool bAll,
	TArray<FFlexVaultBranchInfo>& OutBranches,
	FSourceControlResultInfo& OutResultInfo,
	const FFlexVaultSourceControlCommand* InCancelCommand
)
{
	TArray<FString> BranchArgs = {
		TEXT("branch"),
		TEXT("list"),
		TEXT("--format"),
		TEXT("json"),
		TEXT("--unattended"),
		TEXT("--no-color")
	};
	if (bAll)
	{
		BranchArgs.Add(TEXT("--all"));
	}

	TArray<FString> OutputLines;
	if (!RunFlexVaultCommand(InBinaryPath, InWorkspacePath, BranchArgs, OutputLines, OutResultInfo, false, InCancelCommand))
	{
		return false;
	}

	return ParseFlexVaultBranchList(OutputLines, OutBranches, OutResultInfo);
}

bool RunFlexVaultBranchSwitch(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	const FString& InBranch,
	TArray<FString>& OutUpdatedFiles,
	TArray<FString>& OutConflictedFiles,
	FSourceControlResultInfo& OutResultInfo,
	const FFlexVaultSourceControlCommand* InCancelCommand
)
{
	TArray<FString> Args = {
		TEXT("branch"),
		TEXT("switch"),
		InBranch,
		TEXT("--format"),
		TEXT("json"),
		TEXT("--unattended"),
		TEXT("--no-color")
	};

	TArray<FString> OutputLines;
	if (!RunFlexVaultCommand(InBinaryPath, InWorkspacePath, Args, OutputLines, OutResultInfo, false, InCancelCommand))
	{
		return false;
	}

	FString FullOutput = FString::Join(OutputLines, TEXT("\n"));
	TSharedPtr<FJsonObject> JsonObject;
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(FullOutput);
	if (!FJsonSerializer::Deserialize(Reader, JsonObject) || !JsonObject.IsValid())
	{
		OutResultInfo.ErrorMessages.Add(
			LOCTEXT("BranchSwitchJsonError", "FlexVault: Failed to parse branch switch JSON output.")
		);
		return false;
	}

	TSharedPtr<FJsonObject> PayloadObj;
	if (!TryGetFlexVaultEnvelopePayload(JsonObject, PayloadObj))
	{
		OutResultInfo.ErrorMessages.Add(
			LOCTEXT("BranchSwitchPayloadError", "FlexVault: Branch switch JSON envelope is missing 'message.payload'.")
		);
		return false;
	}

	const TArray<TSharedPtr<FJsonValue>>* FilesUpdatedArray = nullptr;
	if (PayloadObj->TryGetArrayField(TEXT("files_updated"), FilesUpdatedArray) && FilesUpdatedArray != nullptr)
	{
		for (const TSharedPtr<FJsonValue>& FileVal : *FilesUpdatedArray)
		{
			if (FileVal.IsValid() && FileVal->Type == EJson::Object)
			{
				TSharedPtr<FJsonObject> FileObj = FileVal->AsObject();
				FString RelativePath;
				if (FileObj->TryGetStringField(TEXT("path"), RelativePath))
				{
					FString FullPath = FPaths::Combine(InWorkspacePath, RelativePath);
					FPaths::NormalizeFilename(FullPath);
					OutUpdatedFiles.Add(FullPath);
				}
			}
		}
	}

	const TArray<TSharedPtr<FJsonValue>>* ConflictedFilesArray = nullptr;
	if (PayloadObj->TryGetArrayField(TEXT("conflicted_files"), ConflictedFilesArray) && ConflictedFilesArray != nullptr)
	{
		for (const TSharedPtr<FJsonValue>& FileVal : *ConflictedFilesArray)
		{
			if (FileVal.IsValid())
			{
				FString RelativePath = FileVal->AsString();
				FString FullPath = FPaths::Combine(InWorkspacePath, RelativePath);
				FPaths::NormalizeFilename(FullPath);
				OutConflictedFiles.Add(FullPath);
			}
		}
	}

	return true;
}

bool EnsureFlexVaultLoggedIn(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	FSourceControlResultInfo& OutResultInfo,
	const FFlexVaultSourceControlCommand* InCancelCommand,
	FString* OutCurrentUser
)
{
	TArray<FString> StatusOutputLines;
	TArray<FString> StatusArgs = {
		TEXT("status"),
		TEXT("--format"),
		TEXT("json"),
		TEXT("--unattended"),
		TEXT("--no-color"),
		TEXT("--skip-remote-update"),
		TEXT("--skip-scan")
	};
	if (!RunFlexVaultCommand(InBinaryPath, InWorkspacePath, StatusArgs, StatusOutputLines, OutResultInfo, false, InCancelCommand))
	{
		return false;
	}

	FString RawJson = FString::Join(StatusOutputLines, TEXT("\n"));
	TSharedPtr<FJsonObject> Envelope;
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(RawJson);
	if (!FJsonSerializer::Deserialize(Reader, Envelope) || !Envelope.IsValid())
	{
		OutResultInfo.ErrorMessages.Add(
			LOCTEXT("EnsureLoggedInJsonError", "FlexVault: Failed to parse JSON envelope while checking login status.")
		);
		return false;
	}

	FString CurrentUser;
	if (!ParseFlexVaultCurrentUser(Envelope, CurrentUser))
	{
		OutResultInfo.ErrorMessages.Add(LOCTEXT("FlexVaultNotLoggedIn",
			"FlexVault: No user is logged in for this workspace. Run 'fxv login <username>' from a terminal before publishing."));
		return false;
	}

	if (OutCurrentUser)
	{
		*OutCurrentUser = CurrentUser;
	}

	return true;
}

bool ParseFlexVaultRemoteAndAuth(
	const TSharedPtr<FJsonObject>& InEnvelope,
	FFlexVaultRemoteInfo& OutRemote,
	FFlexVaultAuthInfo& OutAuth
)
{
	OutRemote = FFlexVaultRemoteInfo();
	OutAuth = FFlexVaultAuthInfo();

	TSharedPtr<FJsonObject> PayloadObj;
	if (!TryGetFlexVaultEnvelopePayload(InEnvelope, PayloadObj))
	{
		return false;
	}

	bool bFoundAny = false;

	const TSharedPtr<FJsonObject>* RemoteObj = nullptr;
	if (PayloadObj->TryGetObjectField(TEXT("remote"), RemoteObj) && RemoteObj != nullptr && (*RemoteObj).IsValid())
	{
		(*RemoteObj)->TryGetStringField(TEXT("mode"), OutRemote.Mode);
		(*RemoteObj)->TryGetStringField(TEXT("broker"), OutRemote.BrokerUrl);
		bFoundAny = true;
	}

	const TSharedPtr<FJsonObject>* AuthObj = nullptr;
	if (PayloadObj->TryGetObjectField(TEXT("auth"), AuthObj) && AuthObj != nullptr && (*AuthObj).IsValid())
	{
		(*AuthObj)->TryGetBoolField(TEXT("required"), OutAuth.bRequired);
		(*AuthObj)->TryGetStringField(TEXT("state"), OutAuth.State);
		(*AuthObj)->TryGetStringField(TEXT("source"), OutAuth.Source);
		bFoundAny = true;
	}

	return bFoundAny;
}

bool TryExtractFlexVaultJsonEnvelope(
	const TArray<FString>& InOutputLines,
	TSharedPtr<FJsonObject>& OutEnvelope
)
{
	OutEnvelope.Reset();
	if (InOutputLines.Num() == 0)
	{
		return false;
	}

	// Fast path: entire output is valid JSON.
	FString RawJson = FString::Join(InOutputLines, TEXT("\n"));
	{
		TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(RawJson);
		if (FJsonSerializer::Deserialize(Reader, OutEnvelope) && OutEnvelope.IsValid())
		{
			return true;
		}
	}

	// Fallback: LaunchProcessWithPipe merges stderr+stdout; skip leading non-JSON lines
	// (such as device-code browser instructions on stderr) and parse from the first '{'.
	for (int32 i = 0; i < InOutputLines.Num(); ++i)
	{
		const FString& Line = InOutputLines[i];
		if (Line.StartsWith(TEXT("{")))
		{
			FString Slice;
			for (int32 j = i; j < InOutputLines.Num(); ++j)
			{
				if (j > i)
				{
					Slice.AppendChar(TEXT('\n'));
				}
				Slice.Append(InOutputLines[j]);
			}
			TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Slice);
			if (FJsonSerializer::Deserialize(Reader, OutEnvelope) && OutEnvelope.IsValid())
			{
				return true;
			}
		}
	}

	OutEnvelope.Reset();
	return false;
}

bool ParseFlexVaultBrokerError(
	const TArray<FString>& InOutputLines,
	FFlexVaultBrokerError& OutBrokerError
)
{
	OutBrokerError = FFlexVaultBrokerError();
	TSharedPtr<FJsonObject> Envelope;
	if (!TryExtractFlexVaultJsonEnvelope(InOutputLines, Envelope))
	{
		return false;
	}

	const TSharedPtr<FJsonObject>* MessageObj = nullptr;
	if (!Envelope->TryGetObjectField(TEXT("message"), MessageObj) || MessageObj == nullptr || !(*MessageObj).IsValid())
	{
		return false;
	}

	const TSharedPtr<FJsonObject>* PayloadObj = nullptr;
	if (!(*MessageObj)->TryGetObjectField(TEXT("payload"), PayloadObj) || PayloadObj == nullptr || !(*PayloadObj).IsValid())
	{
		return false;
	}

	// Standard fxv error envelope: message.kind == "error", message.payload.error_data.kind == "broker-error"
	const TSharedPtr<FJsonObject>* ErrorDataObj = nullptr;
	if (!(*PayloadObj)->TryGetObjectField(TEXT("error_data"), ErrorDataObj) || ErrorDataObj == nullptr || !(*ErrorDataObj).IsValid())
	{
		return false;
	}

	FString ErrorDataKind;
	if (!(*ErrorDataObj)->TryGetStringField(TEXT("kind"), ErrorDataKind) || !ErrorDataKind.Equals(TEXT("broker-error"), ESearchCase::IgnoreCase))
	{
		return false;
	}

	const TSharedPtr<FJsonObject>* BrokerPayloadObj = nullptr;
	if (!(*ErrorDataObj)->TryGetObjectField(TEXT("payload"), BrokerPayloadObj) || BrokerPayloadObj == nullptr || !(*BrokerPayloadObj).IsValid())
	{
		return false;
	}

	(*PayloadObj)->TryGetStringField(TEXT("message"), OutBrokerError.Message);
	(*BrokerPayloadObj)->TryGetStringField(TEXT("reason"), OutBrokerError.Reason);
	(*BrokerPayloadObj)->TryGetStringField(TEXT("broker"), OutBrokerError.BrokerUrl);
	(*BrokerPayloadObj)->TryGetStringField(TEXT("tenant"), OutBrokerError.Tenant);
	(*BrokerPayloadObj)->TryGetStringField(TEXT("repo"), OutBrokerError.Repo);
	int32 HttpStatus = 0;
	if ((*BrokerPayloadObj)->TryGetNumberField(TEXT("http_status"), HttpStatus))
	{
		OutBrokerError.HttpStatus = HttpStatus;
	}

	return !OutBrokerError.Reason.IsEmpty();
}

bool RunFlexVaultBrokerLoginCommand(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	FSourceControlResultInfo& OutResultInfo,
	FString* OutErrorMessage,
	FString* OutUsername,
	FString* OutEmail,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken
)
{
	// Omit --unattended so `fxv login` can launch the interactive browser device flow.
	TArray<FString> Args = {
		TEXT("login"),
		TEXT("--format"),
		TEXT("json"),
		TEXT("--no-color")
	};

	TArray<FString> OutputLines;
	bool bOk = RunFlexVaultCommand(InBinaryPath, InWorkspacePath, Args, OutputLines, OutResultInfo, false, nullptr, 120.0, InCancelToken);
	if (!bOk)
	{
		if (OutErrorMessage != nullptr)
		{
			FFlexVaultBrokerError BrokerErr;
			FString ParsedError;
			if (ParseFlexVaultBrokerError(OutputLines, BrokerErr) && !BrokerErr.Message.IsEmpty())
			{
				*OutErrorMessage = BrokerErr.Message;
			}
			else if (ParseFlexVaultErrorMessage(OutputLines, ParsedError))
			{
				*OutErrorMessage = ParsedError;
			}
			else if (OutResultInfo.ErrorMessages.Num() > 0)
			{
				*OutErrorMessage = OutResultInfo.ErrorMessages.Last().ToString();
			}
		}
		return false;
	}

	TSharedPtr<FJsonObject> Envelope;
	if (TryExtractFlexVaultJsonEnvelope(OutputLines, Envelope))
	{
		TSharedPtr<FJsonObject> PayloadObj;
		if (TryGetFlexVaultEnvelopePayload(Envelope, PayloadObj))
		{
			if (OutUsername != nullptr)
			{
				PayloadObj->TryGetStringField(TEXT("username"), *OutUsername);
			}
			if (OutEmail != nullptr)
			{
				PayloadObj->TryGetStringField(TEXT("email"), *OutEmail);
			}
		}
	}

	return true;
}

bool RunFlexVaultLoginCommand(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	const FString& InUsername,
	FSourceControlResultInfo& OutResultInfo,
	FString* OutErrorMessage
)
{
	TArray<FString> Args = {
		TEXT("login"),
		InUsername,
		TEXT("--format"),
		TEXT("json"),
		TEXT("--unattended"),
		TEXT("--no-color")
	};

	TArray<FString> OutputLines;
	bool bOk = RunFlexVaultCommand(InBinaryPath, InWorkspacePath, Args, OutputLines, OutResultInfo, false, nullptr, 15.0);
	if (!bOk)
	{
		FString ParsedError;
		if (ParseFlexVaultErrorMessage(OutputLines, ParsedError))
		{
			if (OutErrorMessage)
			{
				*OutErrorMessage = ParsedError;
			}
		}
		else if (OutResultInfo.ErrorMessages.Num() > 0 && OutErrorMessage)
		{
			*OutErrorMessage = OutResultInfo.ErrorMessages.Last().ToString();
		}
		return false;
	}

	return true;
}

bool ParseFlexVaultHistory(
	const TArray<FString>& InHistoryOutputLines,
	TArray<FFlexVaultCommitMeta>& OutCommits,
	FSourceControlResultInfo& OutResultInfo
)
{
	FString OutputString = FString::Join(InHistoryOutputLines, TEXT("\n"));
	TSharedPtr<FJsonObject> JsonEnvelope;
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(OutputString);
	if (!FJsonSerializer::Deserialize(Reader, JsonEnvelope) || !JsonEnvelope.IsValid())
	{
		OutResultInfo.ErrorMessages.Add(
			LOCTEXT("HistoryJsonError", "FlexVault: Failed to parse history JSON output.")
		);
		return false;
	}

	TSharedPtr<FJsonObject> PayloadObj;
	if (!TryGetFlexVaultEnvelopePayload(JsonEnvelope, PayloadObj))
	{
		return false;
	}

	const TArray<TSharedPtr<FJsonValue>>* EntriesArray;
	if (PayloadObj->TryGetArrayField(TEXT("entries"), EntriesArray))
	{
		for (const TSharedPtr<FJsonValue>& EntryVal : *EntriesArray)
		{
			TSharedPtr<FJsonObject> EntryObj = EntryVal->AsObject();
			if (EntryObj.IsValid())
			{
				TSharedPtr<FJsonObject> CommitObj = EntryObj->GetObjectField(TEXT("commit"));
				if (CommitObj.IsValid())
				{
					FFlexVaultCommitMeta Meta;
					CommitObj->TryGetStringField(TEXT("branch"), Meta.Branch);
					
					uint64 ParsedRevision = 0;
					if (CommitObj->TryGetNumberField(TEXT("revision"), ParsedRevision))
					{
						Meta.PublishedRevision = ParsedRevision;
					}

					CommitObj->TryGetStringField(TEXT("type"), Meta.CommitType);
					uint64 ParsedDraftRevision = 0;
					if (CommitObj->TryGetNumberField(TEXT("draft_revision"), ParsedDraftRevision))
					{
						Meta.DraftRevision = ParsedDraftRevision;
					}

					EntryObj->TryGetStringField(TEXT("description"), Meta.Description);

					const TSharedPtr<FJsonObject>* AuthorDetailsObj = nullptr;
					if (EntryObj->TryGetObjectField(TEXT("author_details"), AuthorDetailsObj) && AuthorDetailsObj && (*AuthorDetailsObj).IsValid())
					{
						Meta.Author = FormatFlexVaultAuthorAlias(*AuthorDetailsObj);
						Meta.AuthorDetails = FormatFlexVaultAuthor(*AuthorDetailsObj);
					}
					if (Meta.Author.IsEmpty())
					{
						if (!EntryObj->TryGetStringField(TEXT("author_display_name"), Meta.Author) || Meta.Author.IsEmpty())
						{
							EntryObj->TryGetStringField(TEXT("author_id"), Meta.Author);
						}
					}
					if (Meta.AuthorDetails.IsEmpty())
					{
						if (!EntryObj->TryGetStringField(TEXT("author_display_name"), Meta.AuthorDetails) || Meta.AuthorDetails.IsEmpty())
						{
							Meta.AuthorDetails = Meta.Author;
						}
					}

					int64 TimestampMillis = 0;
					EntryObj->TryGetNumberField(TEXT("timestamp_millis_since_epoch_utc"), TimestampMillis);
					Meta.Date = FDateTime::FromUnixTimestamp(TimestampMillis / 1000);

					OutCommits.Add(Meta);
				}
			}
		}
	}

	return true;
}

bool ParseFlexVaultChangeInfo(
	const TArray<FString>& InChangeInfoOutputLines,
	const FFlexVaultCommitMeta& InCommit,
	const FString& InChangeId,
	TMap<FString, TArray<FFlexVaultRevisionDetail>>& OutFileRevisionMap
)
{
	FString RawJson = FString::Join(InChangeInfoOutputLines, TEXT("\n"));
	TSharedPtr<FJsonObject> JsonEnvelope;
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(RawJson);
	if (!FJsonSerializer::Deserialize(Reader, JsonEnvelope) || !JsonEnvelope.IsValid())
	{
		return false;
	}

	TSharedPtr<FJsonObject> PayloadObj;
	if (!TryGetFlexVaultEnvelopePayload(JsonEnvelope, PayloadObj) || !PayloadObj.IsValid())
	{
		return false;
	}

	const TArray<TSharedPtr<FJsonValue>>* ChangesArray = nullptr;
	if (PayloadObj->TryGetArrayField(TEXT("changes"), ChangesArray) && ChangesArray != nullptr)
	{
		for (const TSharedPtr<FJsonValue>& ChangeVal : *ChangesArray)
		{
			if (!ChangeVal.IsValid() || ChangeVal->Type != EJson::Object)
			{
				continue;
			}

			TSharedPtr<FJsonObject> ChangeObj = ChangeVal->AsObject();
			if (!ChangeObj.IsValid())
			{
				continue;
			}

			FString RelPath;
			if (!ChangeObj->TryGetStringField(TEXT("path"), RelPath) || RelPath.IsEmpty())
			{
				continue;
			}
			RelPath.ReplaceInline(TEXT("\\"), TEXT("/"));

			FString ActionStr;
			ChangeObj->TryGetStringField(TEXT("action"), ActionStr);

			int64 ParsedSize = 0;
			ChangeObj->TryGetNumberField(TEXT("size"), ParsedSize);

			FString HashStr;
			if (!ChangeObj->TryGetStringField(TEXT("new_hash"), HashStr) || HashStr.IsEmpty())
			{
				ChangeObj->TryGetStringField(TEXT("old_hash"), HashStr);
			}

			FFlexVaultRevisionDetail Rev;
			if (InCommit.CommitType.Equals(TEXT("draft"), ESearchCase::IgnoreCase) && InCommit.DraftRevision.IsSet())
			{
				// An unparented draft (no prior publish on this branch) has no base revision to add;
				// using it directly keeps this symmetric with the "main.-.N" ChangeId format below.
				Rev.RevisionNumber = InCommit.PublishedRevision.IsSet()
					? static_cast<int32>(InCommit.PublishedRevision.GetValue() + InCommit.DraftRevision.GetValue())
					: static_cast<int32>(InCommit.DraftRevision.GetValue());
			}
			else
			{
				Rev.RevisionNumber = static_cast<int32>(InCommit.PublishedRevision.Get(0));
			}
			Rev.RevisionSpec = InChangeId;
			Rev.Description = InCommit.Description;
			Rev.UserName = InCommit.Author;
			Rev.FileSize = ParsedSize;

			if (ActionStr.Equals(TEXT("Added"), ESearchCase::IgnoreCase) || ActionStr.Equals(TEXT("Add"), ESearchCase::IgnoreCase))
			{
				Rev.Action = TEXT("Add");
			}
			else if (ActionStr.Equals(TEXT("Modified"), ESearchCase::IgnoreCase) || ActionStr.Equals(TEXT("Changed"), ESearchCase::IgnoreCase) || ActionStr.Equals(TEXT("Edit"), ESearchCase::IgnoreCase) || ActionStr.Equals(TEXT("maybe_changed"), ESearchCase::IgnoreCase))
			{
				Rev.Action = TEXT("Edit");
			}
			else if (ActionStr.Equals(TEXT("Deleted"), ESearchCase::IgnoreCase) || ActionStr.Equals(TEXT("Removed"), ESearchCase::IgnoreCase) || ActionStr.Equals(TEXT("Delete"), ESearchCase::IgnoreCase))
			{
				Rev.Action = TEXT("Delete");
			}
			else
			{
				Rev.Action = ActionStr;
			}

			Rev.RelativePath = RelPath;
			Rev.Date = InCommit.Date;

			if (HashStr.StartsWith(TEXT("BLOB:")) || HashStr.StartsWith(TEXT("content:")))
			{
				Rev.ContentAddress = HashStr;
			}
			else if (!HashStr.IsEmpty())
			{
				Rev.ContentAddress = FString::Printf(TEXT("BLOB:%s"), *HashStr);
			}
			else
			{
				Rev.ContentAddress.Empty();
			}

			UE_LOG(LogFlexVault, Verbose, TEXT("FlexVault: Parsed file history change info - File: %s, Action: %s, RevisionSpec: %s, RevisionNumber: %d, Size: %lld"),
				*RelPath, *Rev.Action, *Rev.RevisionSpec, Rev.RevisionNumber, Rev.FileSize);

			OutFileRevisionMap.FindOrAdd(RelPath.ToLower()).Add(Rev);
		}
	}

	return true;
}

FString GetRelativeWorkspacePath(const FString& InFile, const FString& InWorkspacePath)
{
	FString RelativePath = InFile;
	FPaths::MakePathRelativeTo(RelativePath, *InWorkspacePath);
	RelativePath.ReplaceInline(TEXT("\\"), TEXT("/"));
	return RelativePath;
}

FString BuildFlexVaultChangeId(const FFlexVaultCommitMeta& InCommit)
{
	if (InCommit.CommitType.Equals(TEXT("draft"), ESearchCase::IgnoreCase))
	{
		if (!InCommit.DraftRevision.IsSet())
		{
			return FString();
		}

		// An unset PublishedRevision means this draft has no published parent on this branch
		// (e.g. before the branch's first publish). The CLI identifies that state with a literal
		// "-" base-revision segment ("main.-.N"), not "main.0.N" ("0" is a real, different, revision).
		return InCommit.PublishedRevision.IsSet()
			? FString::Printf(TEXT("%s.%llu.%llu"), *InCommit.Branch, InCommit.PublishedRevision.GetValue(), InCommit.DraftRevision.GetValue())
			: FString::Printf(TEXT("%s.-.%llu"), *InCommit.Branch, InCommit.DraftRevision.GetValue());
	}

	if (InCommit.PublishedRevision.IsSet())
	{
		return FString::Printf(TEXT("%s.%llu"), *InCommit.Branch, InCommit.PublishedRevision.GetValue());
	}

	return InCommit.Branch;
}

bool IsFlexVaultDraftRevisionSpec(const FString& InRevisionSpec)
{
	int32 DotCount = 0;
	for (const TCHAR Ch : InRevisionSpec)
	{
		if (Ch == TEXT('.'))
		{
			++DotCount;
		}
	}
	return InRevisionSpec.Contains(TEXT(".-.")) || DotCount >= 2;
}

FString FormatFlexVaultAuthorAlias(const TSharedPtr<FJsonObject>& InAuthorDetails)
{
	if (!InAuthorDetails.IsValid())
	{
		return FString();
	}

	FString Type;
	InAuthorDetails->TryGetStringField(TEXT("type"), Type);

	if (Type.Equals(TEXT("Local"), ESearchCase::IgnoreCase))
	{
		return TEXT("(local user)");
	}
	else if (Type.Equals(TEXT("Service"), ESearchCase::IgnoreCase))
	{
		return TEXT("(service user)");
	}
	else if (Type.Equals(TEXT("FxvUser"), ESearchCase::IgnoreCase))
	{
		FString Username;
		InAuthorDetails->TryGetStringField(TEXT("username"), Username);
		if (!Username.IsEmpty())
		{
			return Username;
		}

		FString DisplayName;
		InAuthorDetails->TryGetStringField(TEXT("display_name"), DisplayName);
		return DisplayName;
	}
	else if (Type.Equals(TEXT("P4User"), ESearchCase::IgnoreCase))
	{
		FString Username;
		InAuthorDetails->TryGetStringField(TEXT("username"), Username);
		if (!Username.IsEmpty())
		{
			return Username;
		}

		FString DisplayName;
		InAuthorDetails->TryGetStringField(TEXT("display_name"), DisplayName);
		return DisplayName;
	}
	else if (Type.Equals(TEXT("GitUser"), ESearchCase::IgnoreCase))
	{
		FString Name;
		InAuthorDetails->TryGetStringField(TEXT("name"), Name);
		if (!Name.IsEmpty())
		{
			return Name;
		}

		FString Email;
		InAuthorDetails->TryGetStringField(TEXT("email"), Email);
		return Email;
	}
	else if (Type.Equals(TEXT("Error"), ESearchCase::IgnoreCase))
	{
		return TEXT("(error)");
	}

	return FString();
}

FString FormatFlexVaultAuthor(const TSharedPtr<FJsonObject>& InAuthorDetails)
{
	if (!InAuthorDetails.IsValid())
	{
		return FString();
	}

	FString Type;
	InAuthorDetails->TryGetStringField(TEXT("type"), Type);

	if (Type.Equals(TEXT("Local"), ESearchCase::IgnoreCase))
	{
		return TEXT("(local user)");
	}
	else if (Type.Equals(TEXT("Service"), ESearchCase::IgnoreCase))
	{
		return TEXT("(service user)");
	}
	else if (Type.Equals(TEXT("FxvUser"), ESearchCase::IgnoreCase))
	{
		FString Username;
		FString DisplayName;
		InAuthorDetails->TryGetStringField(TEXT("username"), Username);
		InAuthorDetails->TryGetStringField(TEXT("display_name"), DisplayName);

		if (!DisplayName.IsEmpty() && !Username.IsEmpty())
		{
			return FString::Printf(TEXT("%s [%s]"), *DisplayName, *Username);
		}
		else if (!DisplayName.IsEmpty())
		{
			return DisplayName;
		}
		else
		{
			return Username;
		}
	}
	else if (Type.Equals(TEXT("GitUser"), ESearchCase::IgnoreCase))
	{
		FString Name;
		FString Email;
		InAuthorDetails->TryGetStringField(TEXT("name"), Name);
		InAuthorDetails->TryGetStringField(TEXT("email"), Email);

		if (!Name.IsEmpty() && !Email.IsEmpty())
		{
			return FString::Printf(TEXT("%s <%s>"), *Name, *Email);
		}
		else if (!Name.IsEmpty())
		{
			return Name;
		}
		else
		{
			return Email;
		}
	}
	else if (Type.Equals(TEXT("P4User"), ESearchCase::IgnoreCase))
	{
		FString Username;
		FString DisplayName;
		FString Email;
		InAuthorDetails->TryGetStringField(TEXT("username"), Username);
		InAuthorDetails->TryGetStringField(TEXT("display_name"), DisplayName);
		InAuthorDetails->TryGetStringField(TEXT("email"), Email);

		TArray<FString> Parts;
		if (!DisplayName.IsEmpty())
		{
			Parts.Add(DisplayName);
		}
		if (!Username.IsEmpty())
		{
			Parts.Add(FString::Printf(TEXT("[%s]"), *Username));
		}
		if (!Email.IsEmpty())
		{
			Parts.Add(FString::Printf(TEXT("<%s>"), *Email));
		}
		Parts.Add(TEXT("(p4)"));
		return FString::Join(Parts, TEXT(" "));
	}
	else if (Type.Equals(TEXT("Error"), ESearchCase::IgnoreCase))
	{
		FString Message;
		InAuthorDetails->TryGetStringField(TEXT("message"), Message);
		return FString::Printf(TEXT("(error: %s)"), *Message);
	}

	return FString();
}

TSharedRef<FFlexVaultSourceControlRevision, ESPMode::ThreadSafe> CreateFlexVaultRevision(
	const FFlexVaultRevisionDetail& InDetail,
	FFlexVaultSourceControlProvider& InProvider,
	const FString& InFileName
)
{
	TSharedRef<FFlexVaultSourceControlRevision, ESPMode::ThreadSafe> Revision = MakeShared<FFlexVaultSourceControlRevision, ESPMode::ThreadSafe>(InProvider);
	Revision->FileName = InFileName;
	Revision->RevisionNumber = InDetail.RevisionNumber;
	Revision->Revision = InDetail.RevisionSpec;
	Revision->Description = InDetail.Description;
	Revision->UserName = InDetail.UserName;
	Revision->Action = InDetail.Action;
	Revision->Date = InDetail.Date;
	Revision->FileSize = (int32)FMath::Min<int64>(InDetail.FileSize, (int64)MAX_int32);
	return Revision;
}

bool QueryFlexVaultFileHistoryDetails(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	TMap<FString, TArray<FFlexVaultRevisionDetail>>& OutFileRevisionMap,
	FSourceControlResultInfo& OutResultInfo,
	const FFlexVaultSourceControlCommand* InCancelCommand
)
{
	TArray<FString> HistoryArgs = {
		TEXT("history"),
		TEXT("--format"),
		TEXT("json"),
		TEXT("--unattended"),
		TEXT("--no-color")
	};
	TArray<FString> OutputLines;
	bool bSucceeded = RunFlexVaultCommand(InBinaryPath, InWorkspacePath, HistoryArgs, OutputLines, OutResultInfo, false, InCancelCommand);
	if (!bSucceeded)
	{
		return false;
	}

	TArray<FFlexVaultCommitMeta> Commits;
	if (!ParseFlexVaultHistory(OutputLines, Commits, OutResultInfo))
	{
		return false;
	}

	for (const FFlexVaultCommitMeta& Commit : Commits)
	{
		if (InCancelCommand && InCancelCommand->IsCanceled())
		{
			break;
		}

		const FString ChangeId = BuildFlexVaultChangeId(Commit);
		if (ChangeId.IsEmpty())
		{
			continue;
		}

		TArray<FString> ChangeInfoArgs = {
			TEXT("changeinfo"),
			ChangeId,
			TEXT("--format"),
			TEXT("json"),
			TEXT("--unattended"),
			TEXT("--no-color")
		};
		TArray<FString> ChangeInfoOutput;
		FSourceControlResultInfo TempResultInfo;

		if (RunFlexVaultCommand(InBinaryPath, InWorkspacePath, ChangeInfoArgs, ChangeInfoOutput, TempResultInfo, true, InCancelCommand))
		{
			ParseFlexVaultChangeInfo(ChangeInfoOutput, Commit, ChangeId, OutFileRevisionMap);
		}
	}

	return true;
}

bool ParseFlexVaultErrorMessage(const TArray<FString>& InOutputLines, FString& OutErrorMessage)
{
	OutErrorMessage.Empty();
	if (InOutputLines.Num() == 0)
	{
		return false;
	}

	// Attempt JSON envelope parsing first
	FString RawJson = FString::Join(InOutputLines, TEXT("\n"));
	TSharedPtr<FJsonObject> Envelope;
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(RawJson);
	if (FJsonSerializer::Deserialize(Reader, Envelope) && Envelope.IsValid())
	{
		TSharedPtr<FJsonObject> PayloadObj;
		if (TryGetFlexVaultEnvelopePayload(Envelope, PayloadObj))
		{
			FString Msg;
			if (PayloadObj->TryGetStringField(TEXT("message"), Msg) && !Msg.IsEmpty())
			{
				OutErrorMessage = Msg;
				return true;
			}
		}
	}

	// Fall back to collecting non-empty raw text lines
	TArray<FString> NonEmptyLines;
	for (const FString& Line : InOutputLines)
	{
		FString Trimmed = Line;
		Trimmed.TrimStartAndEndInline();
		if (!Trimmed.IsEmpty())
		{
			NonEmptyLines.Add(Trimmed);
		}
	}

	if (NonEmptyLines.Num() > 0)
	{
		OutErrorMessage = FString::Join(NonEmptyLines, TEXT(" "));
		return true;
	}

	return false;
}

bool IsFlexVaultFormatIncompatibilityError(const FString& InErrorMessage)
{
	return InErrorMessage.Contains(TEXT("format version"), ESearchCase::IgnoreCase) ||
	       InErrorMessage.Contains(TEXT("RepositoryFormatTooOld"), ESearchCase::IgnoreCase) ||
	       InErrorMessage.Contains(TEXT("RepositoryFormatTooNew"), ESearchCase::IgnoreCase) ||
	       InErrorMessage.Contains(TEXT("cannot be upgraded and must be recreated"), ESearchCase::IgnoreCase);
}

bool IsFlexVaultRepositoryUpgradeRequired(int32 InExitCode, const FString& InErrorMessage)
{
	return InExitCode == FlexVaultExitCodes::RepositoryUpgradeRequired ||
	       InErrorMessage.Contains(TEXT("fxv repo upgrade"), ESearchCase::IgnoreCase);
}

TArray<FString> BuildFlexVaultFetchArgs(bool bRepair)
{
	TArray<FString> Args;
	Args.Add(TEXT("fetch"));
	if (bRepair)
	{
		Args.Add(TEXT("--repair"));
	}
	Args.Add(TEXT("--format"));
	Args.Add(TEXT("json"));
	Args.Add(TEXT("--unattended"));
	Args.Add(TEXT("--no-color"));
	return Args;
}

bool ParseFlexVaultFetch(
	const TArray<FString>& InFetchOutputLines,
	FFlexVaultFetchResult& OutFetchResult,
	FSourceControlResultInfo& OutResultInfo
)
{
	OutFetchResult = FFlexVaultFetchResult();
	FString CombinedJson = FString::Join(InFetchOutputLines, TEXT("\n"));

	TSharedPtr<FJsonObject> Envelope;
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(CombinedJson);
	if (!FJsonSerializer::Deserialize(Reader, Envelope) || !Envelope.IsValid())
	{
		OutResultInfo.ErrorMessages.Add(LOCTEXT("FetchJsonMalformed", "Failed to parse FlexVault fetch JSON output."));
		return false;
	}

	TSharedPtr<FJsonObject> PayloadObj;
	if (!TryGetFlexVaultEnvelopePayload(Envelope, PayloadObj) || !PayloadObj.IsValid())
	{
		OutResultInfo.ErrorMessages.Add(LOCTEXT("FetchJsonNoPayload", "Missing payload object in FlexVault fetch response."));
		return false;
	}

	int64 Bytes = 0;
	if (PayloadObj->TryGetNumberField(TEXT("bytes_downloaded"), Bytes))
	{
		OutFetchResult.BytesDownloaded = Bytes;
	}

	const TArray<TSharedPtr<FJsonValue>>* RepairedArray = nullptr;
	if (PayloadObj->TryGetArrayField(TEXT("repaired_files"), RepairedArray) && RepairedArray)
	{
		for (const TSharedPtr<FJsonValue>& Val : *RepairedArray)
		{
			if (Val.IsValid())
			{
				OutFetchResult.RepairedFiles.Add(Val->AsString());
			}
		}
	}

	return true;
}

bool RunFlexVaultFetch(
	const FString& InBinaryPath,
	const FString& InWorkspacePath,
	FFlexVaultFetchResult& OutFetchResult,
	FSourceControlResultInfo& OutResultInfo,
	bool bRepair,
	const FFlexVaultSourceControlCommand* InCancelCommand,
	double InTimeoutSeconds,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken,
	int32* OutReturnCode,
	TOptional<FFlexVaultBrokerError>* OutBrokerError
)
{
	TArray<FString> Args = BuildFlexVaultFetchArgs(bRepair);
	TArray<FString> OutputLines;
	bool bSuccess = RunFlexVaultCommand(
		InBinaryPath,
		InWorkspacePath,
		Args,
		OutputLines,
		OutResultInfo,
		false,
		InCancelCommand,
		InTimeoutSeconds,
		InCancelToken,
		OutReturnCode
	);

	if (!bSuccess)
	{
		if (OutBrokerError)
		{
			FFlexVaultBrokerError BrokerError;
			if (ParseFlexVaultBrokerError(OutputLines, BrokerError))
			{
				*OutBrokerError = BrokerError;
			}
		}
		return false;
	}

	return ParseFlexVaultFetch(OutputLines, OutFetchResult, OutResultInfo);
}

TArray<FString> BuildFlexVaultDiffArgs(const FString& InTargetRevision)
{
	TArray<FString> Args;
	Args.Add(TEXT("diff"));
	Args.Add(TEXT("**"));
	Args.Add(InTargetRevision);
	Args.Add(TEXT("--no-pager"));
	Args.Add(TEXT("--unattended"));
	Args.Add(TEXT("--no-color"));
	return Args;
}

bool ParseFlexVaultDiffChangedFiles(const TArray<FString>& InDiffOutputLines, TArray<FString>& OutChangedFiles)
{
	OutChangedFiles.Empty();
	bool bInChangedFilesSection = false;

	for (const FString& RawLine : InDiffOutputLines)
	{
		const FString Line = RawLine.TrimStartAndEnd();

		if (Line.Equals(TEXT("Changed files:"), ESearchCase::IgnoreCase))
		{
			bInChangedFilesSection = true;
			continue;
		}

		if (bInChangedFilesSection)
		{
			if (Line.IsEmpty() || Line.StartsWith(TEXT("###")) || Line.StartsWith(TEXT("Compared ")) || Line.StartsWith(TEXT("No files changed")))
			{
				break;
			}

			FString ActionStr;
			FString FilePathStr;
			if (Line.Split(TEXT(" "), &ActionStr, &FilePathStr, ESearchCase::CaseSensitive, ESearchDir::FromStart))
			{
				FilePathStr = FilePathStr.TrimStartAndEnd();
				if (!FilePathStr.IsEmpty())
				{
					FilePathStr.ReplaceInline(TEXT("\\"), TEXT("/"));
					OutChangedFiles.Add(FilePathStr);
				}
			}
		}
	}

	return true;
}

bool IsFlexVaultSourceCodeFile(const FString& InFilePath)
{
	const FString Ext = FPaths::GetExtension(InFilePath).ToLower();
	return Ext == TEXT("h")
		|| Ext == TEXT("hpp")
		|| Ext == TEXT("inl")
		|| Ext == TEXT("cpp")
		|| Ext == TEXT("c")
		|| Ext == TEXT("cc")
		|| Ext == TEXT("cxx")
		|| Ext == TEXT("cs")
		|| Ext == TEXT("uproject")
		|| Ext == TEXT("uplugin");
}

#if SOURCE_CONTROL_WITH_SLATE
void UpdateFlexVaultHistorySyncDisabledStates(
	TArray<TSharedPtr<FFlexVaultHistoryCommitItem>>& InCommits,
	const FString& InCurrentHeadChangeId,
	bool bCanCompileLocally
)
{
	// Programmers with local compiler can sync to any revision
	if (bCanCompileLocally)
	{
		for (TSharedPtr<FFlexVaultHistoryCommitItem>& Commit : InCommits)
		{
			if (Commit.IsValid())
			{
				Commit->bSyncDisabled = false;
				Commit->DisabledReason.Empty();
			}
		}
		return;
	}

	// Non-local compilers (precompiled binaries / non-engineers):
	// Find index of current workspace head in the list
	int32 HeadIndex = INDEX_NONE;
	if (!InCurrentHeadChangeId.IsEmpty())
	{
		for (int32 i = 0; i < InCommits.Num(); ++i)
		{
			if (InCommits[i].IsValid() && InCommits[i]->ChangeId == InCurrentHeadChangeId)
			{
				HeadIndex = i;
				break;
			}
		}
	}

	// First reset all commits
	for (TSharedPtr<FFlexVaultHistoryCommitItem>& Commit : InCommits)
	{
		if (Commit.IsValid())
		{
			Commit->bSyncDisabled = false;
			Commit->DisabledReason.Empty();
		}
	}

	// If Head is found:
	// InCommits is sorted newest (index 0) to oldest (index N-1).
	// Future commits relative to Head are indices 0 to HeadIndex - 1.
	// Past commits relative to Head are indices HeadIndex + 1 to InCommits.Num() - 1.
	if (HeadIndex != INDEX_NONE)
	{
		// Check future commits (from Head towards index 0):
		// As soon as any commit along this path has code changes, that commit and all subsequent future commits are disabled.
		bool bEncounteredCodeFuture = false;
		for (int32 i = HeadIndex - 1; i >= 0; --i)
		{
			TSharedPtr<FFlexVaultHistoryCommitItem>& Commit = InCommits[i];
			if (!Commit.IsValid())
			{
				continue;
			}

			if (Commit->bHasCodeChanges)
			{
				bEncounteredCodeFuture = true;
				Commit->bSyncDisabled = true;
				Commit->DisabledReason = TEXT("Contains C++ source code changes that would cause a binary mismatch with the running editor. Recompile locally (Engineer Mode) or sync matching precompiled binaries (e.g. via UGS or build pipeline).");
			}
			else if (bEncounteredCodeFuture)
			{
				Commit->bSyncDisabled = true;
				Commit->DisabledReason = TEXT("Syncing forward incorporates intermediate C++ source code changes, causing a binary mismatch. Recompile locally or sync matching precompiled binaries.");
			}
		}

		// Check past commits (from Head towards older commits):
		// As soon as any commit along this path has code changes, syncing past it would revert code changes without local build.
		bool bEncounteredCodePast = false;
		for (int32 i = HeadIndex + 1; i < InCommits.Num(); ++i)
		{
			TSharedPtr<FFlexVaultHistoryCommitItem>& Commit = InCommits[i];
			if (!Commit.IsValid())
			{
				continue;
			}

			if (InCommits[i - 1].IsValid() && InCommits[i - 1]->bHasCodeChanges)
			{
				bEncounteredCodePast = true;
			}

			if (bEncounteredCodePast || Commit->bHasCodeChanges)
			{
				Commit->bSyncDisabled = true;
				Commit->DisabledReason = Commit->bHasCodeChanges
					? TEXT("Contains C++ source code changes that would cause a binary mismatch with the running editor. Recompile locally (Engineer Mode) or sync matching precompiled binaries (e.g. via UGS or build pipeline).")
					: TEXT("Syncing back reverts intermediate C++ source code changes, causing a binary mismatch with current binaries. Recompile locally or sync matching precompiled binaries.");
			}
		}
	}
	else
	{
		// Fallback when Head is not in the displayed list (e.g. viewing another branch or pagination limit):
		// In a branch history (sorted newest at index 0 to oldest at index N-1),
		// if an older commit introduces code changes, all newer commits built upon it also contain those code changes.
		bool bEncounteredCode = false;
		for (int32 i = InCommits.Num() - 1; i >= 0; --i)
		{
			TSharedPtr<FFlexVaultHistoryCommitItem>& Commit = InCommits[i];
			if (!Commit.IsValid())
			{
				continue;
			}

			if (Commit->bHasCodeChanges)
			{
				bEncounteredCode = true;
				Commit->bSyncDisabled = true;
				Commit->DisabledReason = TEXT("Contains C++ source code changes that would cause a binary mismatch with the running editor. Recompile locally (Engineer Mode) or sync matching precompiled binaries (e.g. via UGS or build pipeline).");
			}
			else if (bEncounteredCode)
			{
				Commit->bSyncDisabled = true;
				Commit->DisabledReason = TEXT("Incorporates earlier C++ source code changes from this branch that would cause a binary mismatch with the running editor. Recompile locally or sync matching precompiled binaries.");
			}
		}
	}
}
#endif

bool RunFlexVaultAuthStatus(
	const FString& InBinaryPath,
	const FString& InWorkingDir,
	FFlexVaultAuthStatusResult& OutStatus,
	FString* OutErrorMessage,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken)
{
	OutStatus = FFlexVaultAuthStatusResult();

	TArray<FString> Args = { TEXT("login"), TEXT("--status"), TEXT("--format"), TEXT("json"), TEXT("--no-color") };
	TArray<FString> OutputLines;
	FSourceControlResultInfo ResultInfo;
	const bool bOk = RunFlexVaultCommand(
		InBinaryPath,
		InWorkingDir,
		Args,
		OutputLines,
		ResultInfo,
		/*bIgnoreError=*/true,
		/*InCancelCommand=*/nullptr,
		/*InTimeoutSeconds=*/15.0,
		InCancelToken
	);

	TSharedPtr<FJsonObject> Envelope;
	const FString JsonStr = FString::Join(OutputLines, TEXT("\n"));
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(JsonStr);
	if (FJsonSerializer::Deserialize(Reader, Envelope) && Envelope.IsValid())
	{
		const TSharedPtr<FJsonObject>* MessageObj = nullptr;
		if (Envelope->TryGetObjectField(TEXT("message"), MessageObj) && MessageObj && MessageObj->IsValid())
		{
			FString Kind;
			(*MessageObj)->TryGetStringField(TEXT("kind"), Kind);
			const TSharedPtr<FJsonObject>* PayloadObj = nullptr;
			if (Kind.Equals(TEXT("auth-status"), ESearchCase::IgnoreCase) &&
				(*MessageObj)->TryGetObjectField(TEXT("payload"), PayloadObj) && PayloadObj && PayloadObj->IsValid())
			{
				(*PayloadObj)->TryGetBoolField(TEXT("authenticated"), OutStatus.bAuthenticated);
				(*PayloadObj)->TryGetStringField(TEXT("broker"), OutStatus.BrokerUrl);
				(*PayloadObj)->TryGetStringField(TEXT("email"), OutStatus.Email);
				(*PayloadObj)->TryGetStringField(TEXT("source"), OutStatus.Source);
				return true;
			}
		}
	}

	if (OutErrorMessage != nullptr)
	{
		if (!ParseFlexVaultErrorMessage(OutputLines, *OutErrorMessage) || OutErrorMessage->IsEmpty())
		{
			*OutErrorMessage = bOk ? TEXT("Unexpected response from fxv login --status.") : TEXT("Failed to check FlexVault authentication status.");
		}
	}
	return false;
}

bool RunFlexVaultTenantList(
	const FString& InBinaryPath,
	const FString& InWorkingDir,
	TArray<FFlexVaultTenantItem>& OutTenants,
	FString* OutErrorMessage,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken)
{
	OutTenants.Empty();

	TArray<FString> Args = { TEXT("tenant"), TEXT("list"), TEXT("--format"), TEXT("json"), TEXT("--no-color") };
	TArray<FString> OutputLines;
	FSourceControlResultInfo ResultInfo;
	const bool bOk = RunFlexVaultCommand(
		InBinaryPath,
		InWorkingDir,
		Args,
		OutputLines,
		ResultInfo,
		/*bIgnoreError=*/true,
		/*InCancelCommand=*/nullptr,
		/*InTimeoutSeconds=*/20.0,
		InCancelToken
	);

	TSharedPtr<FJsonObject> Envelope;
	const FString JsonStr = FString::Join(OutputLines, TEXT("\n"));
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(JsonStr);
	if (bOk && FJsonSerializer::Deserialize(Reader, Envelope) && Envelope.IsValid())
	{
		const TSharedPtr<FJsonObject>* MessageObj = nullptr;
		if (Envelope->TryGetObjectField(TEXT("message"), MessageObj) && MessageObj && MessageObj->IsValid())
		{
			const TSharedPtr<FJsonObject>* PayloadObj = nullptr;
			if ((*MessageObj)->TryGetObjectField(TEXT("payload"), PayloadObj) && PayloadObj && PayloadObj->IsValid())
			{
				const TArray<TSharedPtr<FJsonValue>>* TenantsArray = nullptr;
				if ((*PayloadObj)->TryGetArrayField(TEXT("tenants"), TenantsArray) && TenantsArray)
				{
					for (const TSharedPtr<FJsonValue>& Val : *TenantsArray)
					{
						const TSharedPtr<FJsonObject>* Obj = nullptr;
						if (Val.IsValid() && Val->TryGetObject(Obj) && Obj && Obj->IsValid())
						{
							FFlexVaultTenantItem Item;
							(*Obj)->TryGetStringField(TEXT("tenant_id"), Item.TenantId);
							(*Obj)->TryGetStringField(TEXT("slug"), Item.Slug);
							(*Obj)->TryGetStringField(TEXT("name"), Item.Name);
							(*Obj)->TryGetStringField(TEXT("role"), Item.Role);
							if (!Item.Slug.IsEmpty())
							{
								OutTenants.Add(MoveTemp(Item));
							}
						}
					}
					return true;
				}
			}
		}
	}

	if (OutErrorMessage != nullptr)
	{
		if (!ParseFlexVaultErrorMessage(OutputLines, *OutErrorMessage) || OutErrorMessage->IsEmpty())
		{
			*OutErrorMessage = TEXT("Failed to list FlexVault organizations.");
		}
	}
	return false;
}

bool RunFlexVaultRepoList(
	const FString& InBinaryPath,
	const FString& InWorkingDir,
	const FString& InTenantSlug,
	TArray<FFlexVaultRepoItem>& OutRepos,
	FString* OutErrorMessage,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken)
{
	OutRepos.Empty();

	TArray<FString> Args = { TEXT("repository"), TEXT("list"), TEXT("--tenant"), InTenantSlug, TEXT("--format"), TEXT("json"), TEXT("--no-color") };
	TArray<FString> OutputLines;
	FSourceControlResultInfo ResultInfo;
	const bool bOk = RunFlexVaultCommand(
		InBinaryPath,
		InWorkingDir,
		Args,
		OutputLines,
		ResultInfo,
		/*bIgnoreError=*/true,
		/*InCancelCommand=*/nullptr,
		/*InTimeoutSeconds=*/20.0,
		InCancelToken
	);

	TSharedPtr<FJsonObject> Envelope;
	const FString JsonStr = FString::Join(OutputLines, TEXT("\n"));
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(JsonStr);
	if (bOk && FJsonSerializer::Deserialize(Reader, Envelope) && Envelope.IsValid())
	{
		const TSharedPtr<FJsonObject>* MessageObj = nullptr;
		if (Envelope->TryGetObjectField(TEXT("message"), MessageObj) && MessageObj && MessageObj->IsValid())
		{
			const TSharedPtr<FJsonObject>* PayloadObj = nullptr;
			if ((*MessageObj)->TryGetObjectField(TEXT("payload"), PayloadObj) && PayloadObj && PayloadObj->IsValid())
			{
				const TArray<TSharedPtr<FJsonValue>>* ReposArray = nullptr;
				if ((*PayloadObj)->TryGetArrayField(TEXT("repos"), ReposArray) && ReposArray)
				{
					for (const TSharedPtr<FJsonValue>& Val : *ReposArray)
					{
						const TSharedPtr<FJsonObject>* Obj = nullptr;
						if (Val.IsValid() && Val->TryGetObject(Obj) && Obj && Obj->IsValid())
						{
							FFlexVaultRepoItem Item;
							(*Obj)->TryGetStringField(TEXT("repo_id"), Item.RepoId);
							(*Obj)->TryGetStringField(TEXT("name"), Item.Name);
							(*Obj)->TryGetStringField(TEXT("role"), Item.Role);
							(*Obj)->TryGetStringField(TEXT("uri"), Item.Uri);
							if (!Item.Uri.IsEmpty())
							{
								OutRepos.Add(MoveTemp(Item));
							}
						}
					}
					return true;
				}
			}
		}
	}

	if (OutErrorMessage != nullptr)
	{
		if (!ParseFlexVaultErrorMessage(OutputLines, *OutErrorMessage) || OutErrorMessage->IsEmpty())
		{
			*OutErrorMessage = TEXT("Failed to list FlexVault repositories.");
		}
	}
	return false;
}

bool RunFlexVaultInitWorkspace(
	const FString& InBinaryPath,
	const FString& InTargetPath,
	const FString& InRepoUri,
	bool bLocalOnly,
	FString* OutErrorMessage,
	TSharedPtr<TAtomic<bool>, ESPMode::ThreadSafe> InCancelToken)
{
	TArray<FString> Args = { TEXT("init") };
	if (bLocalOnly)
	{
		Args.Add(TEXT("--local-only"));
	}
	else if (!InRepoUri.IsEmpty())
	{
		Args.Add(InRepoUri);
	}
	Args.Add(TEXT("--path"));
	Args.Add(InTargetPath);
	Args.Add(TEXT("--unattended"));
	Args.Add(TEXT("--format"));
	Args.Add(TEXT("json"));
	Args.Add(TEXT("--no-color"));

	TArray<FString> OutputLines;
	FSourceControlResultInfo ResultInfo;
	const bool bOk = RunFlexVaultCommand(
		InBinaryPath,
		InTargetPath,
		Args,
		OutputLines,
		ResultInfo,
		/*bIgnoreError=*/true,
		/*InCancelCommand=*/nullptr,
		/*InTimeoutSeconds=*/60.0,
		InCancelToken
	);

	if (bOk)
	{
		return true;
	}

	if (OutErrorMessage != nullptr)
	{
		if (!ParseFlexVaultErrorMessage(OutputLines, *OutErrorMessage) || OutErrorMessage->IsEmpty())
		{
			*OutErrorMessage = TEXT("Failed to initialize FlexVault workspace.");
		}
	}
	return false;
}

#undef LOCTEXT_NAMESPACE