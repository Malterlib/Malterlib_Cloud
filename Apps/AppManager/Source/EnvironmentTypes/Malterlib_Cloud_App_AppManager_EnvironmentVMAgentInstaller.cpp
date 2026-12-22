// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>
#include <Mib/Daemon/Daemon>

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentVMAgentInstaller.h"

namespace NMib::NCloud::NAppManager
{
	namespace
	{
		struct CVMBootstrapOutputCaptureActor : public NProcess::CProcessLaunchActor
		{
			struct CState
			{
				NThread::CMutual m_Lock;
				CStr m_Output;
				bool m_bOutputLimitReached = false;
			};

			CVMBootstrapOutputCaptureActor(NStorage::TCSharedPointer<CState> const &_pState);

		protected:
			bool fp_WillFilterOutput() override;
			void fp_FilterOutput(NProcess::EProcessLaunchOutputType _OutputType, CStr &o_Output) override;

		private:
			NStorage::TCSharedPointer<CState> mp_pState;
		};

		CVMBootstrapOutputCaptureActor::CVMBootstrapOutputCaptureActor(NStorage::TCSharedPointer<CState> const &_pState)
			: mp_pState(_pState)
		{
		}

		bool CVMBootstrapOutputCaptureActor::fp_WillFilterOutput()
		{
			return true;
		}

		// Limit captured SSH output because the guest can produce arbitrary amounts of text.
		constexpr umint gc_VMBootstrapMaxOutput = 256 * 1024;

		void CVMBootstrapOutputCaptureActor::fp_FilterOutput(NProcess::EProcessLaunchOutputType _OutputType, CStr &o_Output)
		{
			DMibLock(mp_pState->m_Lock);

			if (mp_pState->m_bOutputLimitReached)
			{
				o_Output.f_Clear();
				return;
			}

			umint nRemaining = gc_VMBootstrapMaxOutput - mp_pState->m_Output.f_GetLen();
			if (umint(o_Output.f_GetLen()) > nRemaining)
			{
				o_Output = o_Output.f_Left(nRemaining) + "\n[Further output omitted]\n";
				mp_pState->m_bOutputLimitReached = true;
			}

			mp_pState->m_Output += o_Output;
		}

		constexpr ch8 const gc_VMAgentSSHAskPassScript[] =
			{
#embed "../Scripts/VMAgent_SSHAskPass.sh"
				, '\0'
			}
		;

		constexpr ch8 const gc_VMAgentSendFilesScript[] =
			{
#embed "../Scripts/VMAgent_SendFiles.sh"
				, '\0'
			}
		;

		constexpr ch8 const gc_VMAgentInstallScript[] =
			{
#embed "../Scripts/VMAgent_Install.sh"
				, '\0'
			}
		;

		// Install the daemon on the VM's system disk so it can start before its application data volume mounts.
		constexpr ch8 const gc_VMAgentGuestDirectory[] = "/opt/Malterlib/Agent";
		constexpr ch8 const gc_VMAgentDaemonName[] = "MalterlibAppManagerAgent";

		// Stage installer inputs in the SSH account's private directory. The privileged installation must be able to trust those files.
		constexpr ch8 const gc_VMBootstrapStageDirectory[] = "\"$HOME/.MalterlibAgentBootstrap\"";

		// Persist the key learned on the first SSH connection in the image bundle so later connections can verify the same guest.
		TCVector<CStr> fg_CreateVMBootstrapSSHOptions(CStr const &_BundleDirectory)
		{
			return fg_CreateVector<CStr>
				(
					"-F"
					, "/dev/null"
					, "-o"
					, "PubkeyAuthentication=no"
					, "-o"
					, "IdentityAgent=none"
					, "-o"
					, "PreferredAuthentications=keyboard-interactive,password"
					, "-o"
					, "StrictHostKeyChecking=accept-new"
					, "-o"
					, "UserKnownHostsFile=\"{}\""_f << (_BundleDirectory / ".BootstrapKnownHosts").f_Replace("%", "%%")
					, "-o"
					, "HostKeyAlias=MalterlibEnvironmentGuest"
					, "-o"
					, "GlobalKnownHostsFile=/dev/null"
					, "-o"
					, "ConnectTimeout=10"
					, "-o"
					, "NumberOfPasswordPrompts=1"
					, "-o"
					, "ServerAliveInterval=15"
					, "-o"
					, "ServerAliveCountMax=4"
					, "-o"
					, "LogLevel=ERROR"
				)
			;
		}

		TCVector<CStr> fg_FindAgentFiles(CStr const &_AgentExecutable)
		{
			CStr AgentDirectory = CFile::fs_GetPath(_AgentExecutable);
			CStr ExecutableName = CFile::fs_GetFile(_AgentExecutable);

			TCVector<CStr> Files;
			auto Candidates = fg_CreateVector<CStr>(ExecutableName, "MalterlibHelper", CFile::fs_GetFileNoExt(ExecutableName) + "VersionInfo.json", "AppManagerSettings.json");
#ifdef DMibLLVMSanitizerRuntime
			Candidates.f_Insert(DMibLLVMSanitizerRuntime);
#endif
			for (auto &File : Candidates)
			{
				if (CFile::fs_FileExists(AgentDirectory / File))
					Files.f_Insert(fg_TempCopy(File));
			}

			return Files;
		}
	}

	CVMAgentInstaller::CVMAgentInstaller(CEnvironmentActorOptions const &_Options)
		: mp_Options(_Options)
	{
	}

	// Include every deployed agent file in the fingerprint. The inputs are filenames, file sizes and modification times at whole-second
	// precision.
	CStr CVMAgentInstaller::fs_GetFingerprint(CStr const &_AgentExecutable)
	{
		CStr AgentDirectory = CFile::fs_GetPath(_AgentExecutable);

		CStr Fingerprint;
		for (auto &File : fg_FindAgentFiles(_AgentExecutable))
			Fingerprint += "{}:{}:{}\n"_f << File << CFile::fs_GetFileSize(AgentDirectory / File) << CFile::fs_GetWriteTime(AgentDirectory / File).f_GetSeconds();

		return Fingerprint;
	}

	// Retry bootstrap while the guest starts. Return true after a successful install or refresh and false if the agent connects before
	// setup needs to finish.
	TCFuture<bool> CVMAgentInstaller::f_Install(CGuest _Guest, CStr _AgentExecutable, CStr _ConnectSettings, TCFunction<void (CStr const &_Status)> _fOnStatus)
	{
		if (_Guest.m_Address.f_IsEmpty())
			co_return DMibErrorInstance("No guest address is available for VM agent setup");

		co_await fp_WriteAskPassScript();

		TCSharedPointer<CInstallation const> pInstallation = fg_Construct(co_await fp_PrepareInstallation(_AgentExecutable, fg_Move(_ConnectSettings)));

		DMibLogWithCategory
			(
				Malterlib/Cloud/AppManager
				, Info
				, "Setting up the agent for environment '{}' through SSH as user '{}' at {}"
				, mp_Options.m_Config.m_Name
				, _Guest.m_Provisioning.m_Username
				, _Guest.m_Address
			)
		;

		// First-boot provisioning can delay Remote Login.
		CStr LastError = "Could not connect to the guest over SSH";
		for (umint iAttempt = 0; iAttempt < 90; ++iAttempt)
		{
			if (iAttempt)
				co_await fp_WaitForRetry();

			if (mp_bAgentConnected)
				co_return false;

			if (mp_bAborted)
				co_return DMibErrorInstance("Environment is stopping");

			auto Result = co_await fp_AttemptInstall(_Guest, pInstallation).f_Wrap();
			if (Result)
				co_return true;

			CStr Error = Result.f_GetExceptionStr();
			if (Error == LastError)
				continue;

			LastError = Error;

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Agent setup attempt for environment '{}' failed. {}", mp_Options.m_Config.m_Name, Error);

			if (auto iNewLine = Error.f_FindChar('\n'); iNewLine >= 0)
				Error = Error.f_Left(iNewLine);

			_fOnStatus("Setting up the environment agent through SSH: {}"_f << fg_AppManager_SanitizeGuestText(Error, 160));
		}

		co_return DMibErrorInstance("Failed to set up the agent in the guest: {}"_f << LastError);
	}

	TCFuture<CStr> CVMAgentInstaller::f_FetchAgentLog(CGuest _Guest)
	{
		if (_Guest.m_Address.f_IsEmpty())
			co_return CStr("No guest address is available for fetching the VM agent log");

		CCommand Command;
		Command.m_LogName = fp_LogName("AgentGuestLog");
		Command.m_Arguments = fp_SSHArguments(_Guest, "sudo -S -p '' tail -n 60 {}/Log/AppManager.log 2>&1"_f << gc_VMAgentGuestDirectory);
		Command.m_Input += _Guest.m_Provisioning.m_Password;
		Command.m_Input += "\n";

		auto Result = co_await fp_Run(_Guest, fg_Move(Command)).f_Wrap();
		if (!Result)
			co_return CStr("Failed to fetch the guest agent log: {}"_f << Result.f_GetExceptionStr());

		co_return fg_AppManager_SanitizeGuestText(Result->m_Output, Result->m_Output.f_GetLen());
	}

	void CVMAgentInstaller::f_SetAgentConnected(bool _bConnected)
	{
		mp_bAgentConnected = _bConnected;

		if (_bConnected && mp_RetryWait && !mp_RetryWait->f_IsSet())
			mp_RetryWait->f_SetResult();
	}

	void CVMAgentInstaller::f_Abort()
	{
		mp_bAborted = true;

		if (mp_RetryWait && !mp_RetryWait->f_IsSet())
			mp_RetryWait->f_SetResult();

		if (mp_CommandExit && !mp_CommandExit->f_IsSet())
			mp_CommandExit->f_SetException(DMibErrorInstance("Environment is stopping"));
	}

	TCFuture<void> CVMAgentInstaller::fp_WriteAskPassScript()
	{
		// Use the askpass helper because bootstrap runs without an interactive terminal.
		CStr AskPassPath = fp_AskPassPath();
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					g_Dispatch(BlockingActorCheckout)
					/ [AskPassPath]()
					{
						CFile::fs_CreateDirectory(CFile::fs_GetPath(AskPassPath));
						CFile::fs_WriteStringToFile(AskPassPath, gc_VMAgentSSHAskPassScript, false, EFileAttrib_Executable);
					}
					% "Failed to write the SSH ask pass helper"
				)
			;
		}

		co_return {};
	}

	auto CVMAgentInstaller::fp_PrepareInstallation(CStr _AgentExecutable, CStr _ConnectSettings) -> TCFuture<CInstallation>
	{
		CInstallation Installation;
		Installation.m_AgentDirectory = CFile::fs_GetPath(_AgentExecutable);

		{
			auto BlockingActorCheckout = fg_BlockingActor();

			Installation.m_AgentFiles = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [_AgentExecutable]()
					{
						return fg_FindAgentFiles(_AgentExecutable);
					}
				)
			;
		}

		// Include the address and launch ID in the connection identity. When the identity and deployed files match and the service is still
		// loaded, refresh the connection file without restarting the daemon.
		CStr ConnectIdentity;
		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Failed to parse the agent connect settings");

			CEJsonSorted ConnectJson = CEJsonSorted::fs_FromString(_ConnectSettings);
			CStr IdentityData = ConnectJson["Address"].f_String() + "\n" + ConnectJson["LaunchID"].f_String();
			ConnectIdentity = NCryptography::CHash_SHA256::fs_DigestFromData(IdentityData.f_GetStr(), IdentityData.f_GetLen()).f_GetString();
		}

		Installation.m_Command = "sudo -S -p '' /bin/sh {0}/Install.sh {0}"_f << gc_VMBootstrapStageDirectory;
		{
			TCVector<CStr> InstallArguments = fg_CreateVector<CStr>
				(
					gc_VMAgentGuestDirectory
					, ConnectIdentity
					, "{}.{}"_f << NDaemon::CDaemon::fs_GetUniquePrefix() << gc_VMAgentDaemonName
					, gc_VMAgentDaemonName
					, CFile::fs_GetFile(_AgentExecutable)
				)
			;
			InstallArguments.f_Insert(Installation.m_AgentFiles);

			for (auto &Argument : InstallArguments)
				Installation.m_Command += " " + NStr::fg_StrEscapeBashSingleQuotes(Argument);
		}
		Installation.m_Command += "; MalterlibStatus=$?; rm -rf {}; exit $MalterlibStatus"_f << gc_VMBootstrapStageDirectory;

		// Send the connection settings over standard input and keep the staged file private because it contains the registration ticket.
		Installation.m_StagedFiles = fg_CreateVector<CInstallation::CStagedFile>
			(
				CInstallation::CStagedFile{.m_Name = "Install.sh", .m_Contents = gc_VMAgentInstallScript}
				, CInstallation::CStagedFile{.m_Name = "AgentConnect.json", .m_Contents = _ConnectSettings + "\n"}
			)
		;

		co_return fg_Move(Installation);
	}

	TCFuture<void> CVMAgentInstaller::fp_AttemptInstall(CGuest _Guest, TCSharedPointer<CInstallation const> _pInstallation)
	{
		auto &Installation = *_pInstallation;

		{
			CCommand Command;
			Command.m_Executable = "/bin/sh";
			Command.m_Arguments = fg_CreateVector<CStr>("-c", gc_VMAgentSendFilesScript, "/bin/sh", Installation.m_AgentDirectory, CStr::fs_Join(Installation.m_AgentFiles, "\n"));
			Command.m_Arguments.f_Insert(fp_SSHArguments(_Guest, "umask 077 && rm -rf {0} && mkdir {0} && cat > {0}/AgentFiles.tar"_f << gc_VMBootstrapStageDirectory));
			Command.m_Timeout = 300.0;

			co_await fp_RunChecked(_Guest, fg_Move(Command), "Transferring the agent files failed");
		}

		for (auto &StagedFile : Installation.m_StagedFiles)
		{
			CCommand Command;
			Command.m_Arguments = fp_SSHArguments(_Guest, "umask 077 && cat > {}/{}"_f << gc_VMBootstrapStageDirectory << StagedFile.m_Name);
			Command.m_Input += StagedFile.m_Contents;
			Command.m_Timeout = 60.0;

			co_await fp_RunChecked(_Guest, fg_Move(Command), "Staging the setup file '{}' failed"_f << StagedFile.m_Name);
		}

		// Keep the connection file separate from sudo's password input. A cached sudo credential can leave standard input unread.
		CCommand Command;
		Command.m_Arguments = fp_SSHArguments(_Guest, Installation.m_Command);
		Command.m_Input += _Guest.m_Provisioning.m_Password;
		Command.m_Input += "\n";
		Command.m_Timeout = 180.0;

		CStr Output = co_await fp_RunChecked(_Guest, fg_Move(Command), "Installing the agent failed");

		[[maybe_unused]] bool bKept = Output.f_Find("MalterlibAgentKept") >= 0;

		DMibLogWithCategory
			(
				Malterlib/Cloud/AppManager
				, Info
				, "{} the agent for environment '{}' in the guest at {}"
				, bKept ? "Kept" : "Installed"
				, mp_Options.m_Config.m_Name
				, _Guest.m_Address
			)
		;

		co_return {};
	}

	TCFuture<CStr> CVMAgentInstaller::fp_RunChecked(CGuest _Guest, CCommand _Command, CStr _Failure)
	{
		_Command.m_LogName = fp_LogName("AgentBootstrap");
		_Command.m_bLogToStdErr = mp_Options.m_bLogLaunchesToStdErr;

		CCommandResult Result = co_await fp_Run(fg_Move(_Guest), fg_Move(_Command));
		if (Result.m_ExitCode != 0)
		{
			CStr Output = fg_AppManager_SanitizeGuestError(Result.m_Output.f_Trim(), 16 * 1024);
			co_return DMibErrorInstance("{} with status {}: {}"_f << _Failure << Result.m_ExitCode << Output);
		}

		co_return fg_Move(Result.m_Output);
	}

	// Wait for the launch notification before sending or closing stdin so the pipe has been set up.
	auto CVMAgentInstaller::fp_Run(CGuest _Guest, CCommand _Command) -> TCFuture<CCommandResult>
	{
		if (mp_bAborted)
			co_return DMibErrorInstance("Environment is stopping");

		NStorage::TCSharedPointer<CVMBootstrapOutputCaptureActor::CState> pOutputState = fg_Construct();

		TCPromiseFuturePair<void> LaunchedPromise;
		TCPromiseFuturePair<uint32> ExitPromise;

		CProcessLaunchActor::CLaunch Launch = CProcessLaunchParams::fs_LaunchExecutable
			(
				_Command.m_Executable
				, _Command.m_Arguments
				, mp_Options.m_RootDirectory
				, [Launched = LaunchedPromise.m_Promise, Exited = ExitPromise.m_Promise](CProcessLaunchStateChangeVariant const &_State, fp64 _TimeSinceStart)
				{
					switch (_State.f_GetTypeID())
					{
					case NProcess::EProcessLaunchState_Launched:
						if (!Launched.f_IsSet())
							Launched.f_SetResult();
						break;
					case NProcess::EProcessLaunchState_LaunchFailed:
						{
							auto &LaunchError = _State.f_Get<NProcess::EProcessLaunchState_LaunchFailed>();

							auto pException = DMibErrorInstance("Failed to launch SSH: {}"_f << LaunchError).f_ExceptionPointer();
							if (!Launched.f_IsSet())
								Launched.f_SetException(pException);
							if (!Exited.f_IsSet())
								Exited.f_SetException(pException);
						}
						break;
					case NProcess::EProcessLaunchState_Exited:
						{
							uint32 ExitCode = _State.f_Get<NProcess::EProcessLaunchState_Exited>();

							if (!Launched.f_IsSet())
								Launched.f_SetResult();
							if (!Exited.f_IsSet())
								Exited.f_SetResult(ExitCode);
						}
						break;
					}
				}
			)
		;

		auto &LaunchParams = Launch.m_Params;
		LaunchParams.m_Environment["SSH_ASKPASS"] = fp_AskPassPath();
		LaunchParams.m_Environment["SSH_ASKPASS_REQUIRE"] = "force";
		LaunchParams.m_Environment["DISPLAY"] = ":0";
		LaunchParams.m_Environment["MALTERLIB_VM_SSH_PASSWORD"] = _Guest.m_Provisioning.m_Password;
		LaunchParams.m_bMergeEnvironment = true;
		LaunchParams.m_bCreateNewProcessGroup = true;

		Launch.m_LogName = _Command.m_LogName;
		Launch.m_ToLog = CProcessLaunchActor::ELogFlag_All;
		// Limit buffering before splitting into lines so an unterminated guest message cannot bypass the capture limit.
		Launch.m_bWholeLineOutput = false;
		if (_Command.m_bLogToStdErr)
			Launch.m_ToLog |= CProcessLaunchActor::ELogFlag_AdditionallyOutputToStdErr;

		mp_CommandExit = ExitPromise.m_Promise;
		auto EndCommand = g_OnScopeExit / [this]
			{
				mp_CommandExit.f_Clear();
			}
		;

		TCActor<NProcess::CProcessLaunchActor> LaunchActor = fg_ConstructActor<CVMBootstrapOutputCaptureActor>(pOutputState);

		auto LaunchSubscription = co_await fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_Launch, Launch, fg_CurrentActor()).f_Wrap();
		if (!LaunchSubscription)
		{
			co_await fg_Move(LaunchActor).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the agent setup launch");

			co_return LaunchSubscription.f_GetException();
		}

		auto LaunchedResult = co_await fg_Move(LaunchedPromise.m_Future).f_Timeout(30.0, "Timed out waiting for SSH to launch").f_Wrap();

		TCAsyncResult<uint32> ExitResult;
		if (LaunchedResult)
		{
			co_await fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_SendStdIn, fg_Move(_Command.m_Input)).f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to send the agent setup input")
			;
			co_await fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_CloseStdIn).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to close the agent setup input");

			ExitResult = co_await fg_Move(ExitPromise.m_Future).f_Timeout(_Command.m_Timeout, "The SSH agent setup attempt timed out").f_Wrap();
		}

		// Terminate the transfer's process group so its shell, tar and SSH processes end together.
		if (!ExitResult)
			co_await fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_TerminateProcessTree).f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end the agent setup");

		co_await fg_Move(LaunchActor).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the agent setup launch");

		if (!LaunchedResult)
			co_return LaunchedResult.f_GetException();

		if (!ExitResult)
			co_return ExitResult.f_GetException();

		CCommandResult Result;
		Result.m_ExitCode = *ExitResult;

		{
			DMibLock(pOutputState->m_Lock);
			Result.m_Output = fg_Move(pOutputState->m_Output);
		}

		co_return fg_Move(Result);
	}

	TCFuture<void> CVMAgentInstaller::fp_WaitForRetry()
	{
		if (mp_bAborted || mp_bAgentConnected)
			co_return {};

		TCPromiseFuturePair<void> Wait;
		mp_RetryWait = Wait.m_Promise;

		TCAsyncResult<void> Result = co_await fg_Move(Wait.m_Future).f_Timeout(5.0, "").f_Wrap();

		co_return {};
	}

	TCVector<CStr> CVMAgentInstaller::fp_SSHArguments(CGuest const &_Guest, CStr const &_GuestCommand) const
	{
		TCVector<CStr> Arguments = fg_CreateVMBootstrapSSHOptions(mp_Options.m_Config.m_VMBundleDirectory);

		// End SSH option parsing before the account and address argument.
		Arguments.f_Insert("--");
		Arguments.f_Insert("{}@{}"_f << _Guest.m_Provisioning.m_Username << _Guest.m_Address);
		Arguments.f_Insert(_GuestCommand);

		return Arguments;
	}

	// Keep the helper outside application accounts' writable storage because it runs with AppManager privileges.
	CStr CVMAgentInstaller::fp_AskPassPath() const
	{
		return mp_Options.m_RootDirectory / "VMBootstrap" / ("{}.AskPass.sh"_f << mp_Options.m_Config.m_Name);
	}

	CStr CVMAgentInstaller::fp_LogName(ch8 const *_pName) const
	{
		return "Environment/{}/{}"_f << mp_Options.m_Config.m_Name << _pName;
	}
}
