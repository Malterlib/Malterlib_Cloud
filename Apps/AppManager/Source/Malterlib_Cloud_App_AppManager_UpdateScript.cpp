// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/LogError>
#include <Mib/Cryptography/RandomID>
#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	CStr const &CAppManagerActor::CUpdateScripts::f_GetScript(EUpdateScript _Script) const
	{
		switch (_Script)
		{
		case EUpdateScript_PreUpdate: return m_PreUpdate;
		case EUpdateScript_PostUpdate: return m_PostUpdate;
		case EUpdateScript_PostLaunch: return m_PostLaunch;
		case EUpdateScript_OnError: return m_OnError;
		}
		DMibNeverGetHere;
		return m_PreUpdate;
	}

	CStr CAppManagerActor::CUpdateScripts::f_GetName(EUpdateScript _Script) const
	{
		switch (_Script)
		{
		case EUpdateScript_PreUpdate: return "PreUpdate";
		case EUpdateScript_PostUpdate: return "PostUpdate";
		case EUpdateScript_PostLaunch: return "PostLaunch";
		case EUpdateScript_OnError: return "OnError";
		}
		DMibNeverGetHere;
		return "Unknown";
	}

	namespace
	{
		// A longer argument would keep bash from being launched. Returns the end of the parameter, which usually has the reason of an error.
		CStr fg_LimitScriptParameter(CStr const &_Parameter, umint _nOtherBytes, bool _bRunAsUser)
		{
#ifdef DPlatformFamily_Windows
			// The limits for the whole command line of CreateProcess, and of the functions that launch as another user
			umint nMaxBytes = _bRunAsUser ? 1024 : 32767;
			nMaxBytes -= fg_Min(nMaxBytes, _nOtherBytes);
			constexpr umint c_nQuotedBytes = 2;
#else
			// Linux limits each argument to 128 KiB with its terminator. The limit of macOS is higher, but shared with the environment.
			umint nMaxBytes = 128 * 1024 - 1;
			constexpr umint c_nQuotedBytes = 1;
#endif
			umint nLength = _Parameter.f_GetLen();
			umint nKept = 0;
			umint nQuotedBytes = 0;
			while (nKept < nLength)
			{
				ch8 Character = _Parameter[nLength - nKept - 1];
				nQuotedBytes += Character == '"' || Character == '\\' ? c_nQuotedBytes : 1;
				if (nQuotedBytes > nMaxBytes)
					break;

				++nKept;
			}

			if (nKept == nLength)
				return _Parameter;

			// Leave room for the mark of the missing text, and don't start in the middle of a character
			nKept -= fg_Min(nKept, umint(4));
			while (nKept && (uint8(_Parameter[nLength - nKept]) & 0xc0) == 0x80)
				--nKept;

			// The space makes the launch on Windows quote the parameter, which otherwise splits it at tabs and line breaks
			return "... " + _Parameter.f_Right(nKept);
		}
	}

	auto CAppManagerActor::fp_RunBashScript
		(
			CAppManagerEnvironmentInterface::CEnvironmentScript _Script
			, NStr::CStrSecure _RunAsUserPassword
			, fp64 _Timeout
			, TCSharedPointer<CApplication> _pApplication
			, bool _bPostLaunch
		)
		-> TCFuture<void>
	{
		struct CState
		{
			void f_Replied()
			{
				m_bReplied = true;
				fg_Move(m_LaunchActor).f_Destroy().f_DiscardResult();
				m_AbortRegistration.f_Clear();
				m_RemovalRegistration.f_Clear();
				m_TimeoutSubscription.f_Clear();
			}

			TCPromise<void> m_Promise;
			TCActor<CProcessLaunchActor> m_LaunchActor;
			CActorSubscription m_LaunchSubscription;
			CActorSubscription m_AbortRegistration;
			CActorSubscription m_RemovalRegistration;
			CActorSubscription m_TimeoutSubscription;
			CStr m_TimeoutError;
			CStr m_ErrorOutput;
			CStr m_StdOutput;
			CStr m_AllOutput;

			bool m_bReplied = false;
		};

		TCSharedPointer<CState> pState = fg_Construct();

		if (_Script.m_Script.f_IsEmpty())
			return pState->m_Promise <<= g_Void;

		// Refuse new scripts as soon as shutdown begins, before the cancellation pass reaches running scripts.
		if (mp_State.m_bStoppingApp || mp_Shutdown.f_RefusesLaunches())
			return pState->m_Promise <<= DMibErrorInstance("The AppManager is shutting down");

		CStr Description = _Script.m_Description;

		pState->m_LaunchActor = fg_ConstructActor<CProcessLaunchActor>();

		CStr FileName = CFile::fs_GetExpandedPath(_Script.m_Script, _Script.m_Directory);

		auto fReportError = [pState, Description](CStr const &_Error)
			{
				if (pState->m_bReplied)
					return;
				pState->m_Promise.f_SetException(DMibErrorInstance(pState->m_TimeoutError.f_IsEmpty() ? _Error : pState->m_TimeoutError));
				pState->f_Replied();
			}
		;

		if (_Timeout > 0.0)
		{
			fg_OneshotTimerAbortable
				(
					_Timeout
					, [pState, _Timeout]() -> TCFuture<void>
					{
						if (pState->m_bReplied)
							co_return {};

						pState->m_TimeoutError = "The script timed out after {} minutes"_f << (_Timeout / 60.0).f_ToIntRound();
						co_await fg_TempCopy(pState->m_LaunchActor)(&CProcessLaunchActor::f_TerminateProcessTree).f_Wrap()
							> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end an update script that timed out")
						;

						co_return {};
					}
				)
				> [pState](TCAsyncResult<CActorSubscription> &&_Subscription)
				{
					if (!_Subscription)
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to limit the time of an update script: {}", _Subscription.f_GetExceptionStr());
					else if (!pState->m_bReplied)
						pState->m_TimeoutSubscription = fg_Move(*_Subscription);
				}
			;
		}

		// End the script's process group. A child left running can keep the script's output open after bash exits.
		auto fAbort = [pState, fReportError](CStr const &_Reason) -> TCFuture<void>
			{
				if (!pState->m_LaunchActor)
				{
					fReportError(_Reason);
					return g_Void;
				}

				TCFuture<void> Terminated = fsp_TerminateLaunch(pState->m_LaunchActor);
				fReportError(_Reason);

				return fg_Move(Terminated);
			}
		;

		pState->m_AbortRegistration = mp_Shutdown.f_RegisterAbort
			(
				[fAbort]
				{
					fAbort("The AppManager is shutting down") > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end the update script at shutdown");
				}
			)
		;

		if (_pApplication)
		{
			uint64 iProcess = ++mp_iRunningUpdateProcess;
			auto &RunningProcess = mp_RunningUpdateProcesses[iProcess];
			RunningProcess.m_pApplication = _pApplication;
			RunningProcess.m_bPostLaunch = _bPostLaunch;
			RunningProcess.m_fAbort = [fAbort]() -> TCFuture<void>
				{
					return fAbort("The application is being removed");
				}
			;
			pState->m_RemovalRegistration = g_ActorSubscription / [this, iProcess]
				{
					mp_RunningUpdateProcesses.f_Remove(iProcess);
				}
			;
		}

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "[{}] Launch update script", Description);

		CStr BashPath = CProcessLaunch::fs_GetBashPath();
		umint nOtherBytes = fg_Max(BashPath.f_GetLen(), umint(260)) + FileName.f_GetLen() + 16; // With quotes, spaces and the full path of a bash found through PATH

		CProcessLaunchParams LaunchParams = CProcessLaunchParams::fs_LaunchExecutable
			(
				BashPath
				, fg_CreateVector<CStr>(FileName, fg_LimitScriptParameter(_Script.m_Parameter, nOtherBytes, !_Script.m_RunAsUser.f_IsEmpty()))
				, _Script.m_Directory
				, [pState, Description, fReportError](CProcessLaunchStateChangeVariant const &_State, fp64 _TimeSinceStart)
				{
					if (!pState->m_LaunchActor)
						return;

					switch (_State.f_GetTypeID())
					{
					case NProcess::EProcessLaunchState_Launched:
						{
							DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "[{}] Launched update script", Description);
						}
						break;
					case NProcess::EProcessLaunchState_LaunchFailed:
						{
							auto &LaunchError = _State.f_Get<NProcess::EProcessLaunchState_LaunchFailed>();
							fReportError(fg_Format("Failed to launch bash script: {}", LaunchError));
						}
						break;
					case NProcess::EProcessLaunchState_Exited:
						{
							auto ExitStatus = _State.f_Get<NProcess::EProcessLaunchState_Exited>();
							// A background command can keep the output open after bash exits. Preserve the timeout error if the process exited before the pipes closed.
							if (ExitStatus != 0 || !pState->m_TimeoutError.f_IsEmpty())
							{
								auto ErrorOutput = fsp_LimitErrorLogSize(pState->m_AllOutput.f_Trim(), 128);
								if (ErrorOutput.f_IsEmpty())
									fReportError(fg_Format("Exit status: {}", ExitStatus));
								else
									fReportError(fg_Format("Exit status: {}{\n}{\n}{}", ExitStatus, ErrorOutput));
							}
							else
							{
								DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "[{}] Bash script exited with success", Description);
								if (!pState->m_bReplied)
								{
									pState->m_Promise.f_SetResult();
									pState->f_Replied();
								}
							}
						}
						break;
					}
				}
			)
		;

		LaunchParams.m_fOnOutput = [pState, Description](EProcessLaunchOutputType _OutputType, NMib::NStr::CStr const &_Output)
			{
				if (!pState->m_LaunchActor)
					return;
				if (_Output.f_IsEmpty())
					return;
				DMibLogCategory(Malterlib/Cloud/AppManager);
				auto Output = _Output.f_TrimRight("\r\n");
				NMib::NLog::CSysLogCatScope AppScope(NMib::fg_GetSys()->f_GetLogger(), Description);
				if (_OutputType == EProcessLaunchOutputType_StdOut)
				{
					DMibLog(Info, "{}", Output);
					pState->m_StdOutput += _Output;
					pState->m_AllOutput += _Output;
				}
				else
				{
					DMibLog(Error, "{}", Output);
					pState->m_ErrorOutput += _Output;
					pState->m_AllOutput += _Output;
				}
			}
		;

		LaunchParams.m_RunAsUser = _Script.m_RunAsUser;
#ifdef DPlatformFamily_Windows
		LaunchParams.m_RunAsUserPassword = _RunAsUserPassword;
#endif
		LaunchParams.m_RunAsGroup = _Script.m_RunAsGroup;

		for (auto &Value : _Script.m_Environment)
			LaunchParams.m_Environment[_Script.m_Environment.fs_GetKey(Value)] = Value;

		LaunchParams.m_bMergeEnvironment = true;
		LaunchParams.m_bAllowExecutableLocate = true;
		LaunchParams.m_bCreateNewProcessGroup = true;

		pState->m_LaunchActor(&CProcessLaunchActor::f_Launch, LaunchParams, fg_ThisActor(this)) > [pState, Description, fReportError](TCAsyncResult<CActorSubscription> &&_Subscription)
			{
				if (!pState->m_LaunchActor)
					return;
				if (!_Subscription)
				{
					fReportError(fg_Format("[{}] Failed to launch bash script: {}", Description, _Subscription.f_GetExceptionStr()));
					return;
				}
				pState->m_LaunchSubscription = fg_Move(*_Subscription);
			}
		;

		return pState->m_Promise.f_Future();
	}

	auto CAppManagerActor::fp_RunUpdateScript
		(
			TCSharedPointer<CApplication> _pApplication
			, EUpdateScript _Script
			, CStr _Param
			, CVersionManager::CVersionIDAndPlatform _VersionID
			, CVersionManager::CVersionInformation const *_pVersionInformation
			, CVersionManager::CVersionIDAndPlatform _PreviousVersionID
			, CVersionManager::CVersionInformation _PreviousVersionInformation
			, fp64 _TimeSinceUpdateStart
			, bool _bOperationWaits
		)
		-> TCFuture<void>
	{
		CStr Script = _pApplication->m_Settings.m_UpdateScripts.f_GetScript(_Script);
		if (Script.f_IsEmpty())
			co_return {};

		// The removal has already ended the running scripts, and a new one could keep the storage busy
		if (_pApplication->f_IsRemoving() || fp_UpdateLostParent(*_pApplication))
			co_return DMibErrorInstance("Cannot run update script: application '{}' or its parent was removed"_f << _pApplication->m_Name);

		umint nDependencyRemovals = _pApplication->m_nDependencyRemovals;

		CAppManagerEnvironmentInterface::CEnvironmentScript EnvironmentScript;
		EnvironmentScript.m_Description = fg_Format("{}/{}", _pApplication->m_Name, _pApplication->m_Settings.m_UpdateScripts.f_GetName(_Script));
		EnvironmentScript.m_Script = Script;
		EnvironmentScript.m_Application = _pApplication->m_Name;
		EnvironmentScript.m_Parameter = _Param;

		auto &Environment = EnvironmentScript.m_Environment;

		if (!mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(*_pApplication))
		{
			EnvironmentScript.m_Directory = _pApplication->f_GetDirectory();

			Environment["HOME"] = _pApplication->f_GetDirectory() + "/.home";
			Environment["TMPDIR"] = _pApplication->f_GetDirectory() + "/.tmp";
#ifdef DPlatformFamily_Windows
			Environment["TMP"] = _pApplication->f_GetDirectory() + "/.tmp";
			Environment["TEMP"] = _pApplication->f_GetDirectory() + "/.tmp";
#endif
		}

		Environment["MalterlibCloud_TimeSinceStart"] = fg_Format("{fe1}", _TimeSinceUpdateStart);
		Environment["MalterlibCloud_Application"] = _pApplication->m_Name;
		Environment["MalterlibCloud_VersionApplication"] = _pApplication->m_Settings.m_VersionManagerApplication;

		auto fAddVersionInformation = [&](CStr const &_Prefix, CVersionManager::CVersionIDAndPlatform const &_VersionID, CVersionManager::CVersionInformation const *_pVersionInformation)
			{
				auto fPrefixName = [&](CStr const &_Name) -> CStr
					{
						return "MalterlibCloud_{}{}"_f << _Prefix << _Name;
					}
				;

				if (_VersionID.f_IsValid())
				{
					Environment[fPrefixName("Version")] = CStr::fs_ToStr(_VersionID);
					Environment[fPrefixName("VersionID")] = CStr::fs_ToStr(_VersionID.m_VersionID);
					Environment[fPrefixName("VersionBranch")] = _VersionID.m_VersionID.m_Branch;
					Environment[fPrefixName("VersionMajor")] = CStr::fs_ToStr(_VersionID.m_VersionID.m_Major);
					Environment[fPrefixName("VersionMinor")] = CStr::fs_ToStr(_VersionID.m_VersionID.m_Minor);
					Environment[fPrefixName("VersionRevision")] = CStr::fs_ToStr(_VersionID.m_VersionID.m_Revision);
					Environment[fPrefixName("VersionPlatform")] = _VersionID.m_Platform;
				}
				else
				{
					Environment[fPrefixName("Version")] = "Unknown";
					Environment[fPrefixName("VersionID")] = "Unknown";
				}

				if (!_pVersionInformation)
					return;

				Environment[fPrefixName("Time")] = "{}"_f << _pVersionInformation->m_Time.f_ToLocal();
				Environment[fPrefixName("Configuration")] = "{}"_f << _pVersionInformation->m_Configuration;
				Environment[fPrefixName("Tags")] = "{vs,vb}"_f << _pVersionInformation->m_Tags;
				Environment[fPrefixName("RetrySequence")] = "{}"_f << _pVersionInformation->m_RetrySequence;
				Environment[fPrefixName("ExtraInfo")] = _pVersionInformation->m_ExtraInfo.f_IsValid() ? _pVersionInformation->m_ExtraInfo.f_ToString(nullptr) : CStr("{}");
				Environment[fPrefixName("NumFiles")] = "{}"_f << _pVersionInformation->m_nFiles;
				Environment[fPrefixName("NumBytes")] = "{}"_f << _pVersionInformation->m_nBytes;
			}
		;

		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Failed to encode version metadata for the update script");
			fAddVersionInformation("", _VersionID, _pVersionInformation);
			fAddVersionInformation("Previous", _PreviousVersionID, &_PreviousVersionInformation);
		}

		if (_pVersionInformation)
		{
			if (auto pUpdateScriptEnv = _pVersionInformation->m_ExtraInfo.f_GetMember("UpdateScriptEnvironment", EJsonType_Object))
			{
				for (auto &Member : pUpdateScriptEnv->f_Object())
				{
					if (!Member.f_Value().f_IsString())
					{
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "[{}] Invalid type in UpdateScriptEnvironment.{}", EnvironmentScript.m_Description, Member.f_Name());
						continue;
					}

					Environment[Member.f_Name()] = Member.f_Value().f_String();
				}
			}
		}

		if (!_pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty())
		{
			auto *pFindEnvironment = mp_pEnvironmentManager->m_Environments.f_FindEqual(_pApplication->m_Settings.m_LaunchEnvironment);
			if (!pFindEnvironment)
				co_return DMibErrorInstance("Cannot run update script: no such environment '{}'"_f << _pApplication->m_Settings.m_LaunchEnvironment);

			auto pEnvironment = *pFindEnvironment;

			if (pEnvironment->m_bStoppedManually)
				co_return DMibErrorInstance("Cannot run update script: environment '{}' was stopped. Start it with --environment-start."_f << pEnvironment->m_Name);

			// Treat scripts running in containers or VMs as guest waits. Count them separately so idle checks still see them if the
			// application operation ends first.
			bool bGuestWait = _bOperationWaits && pEnvironment->m_Settings.f_Traits().m_bRunsInGuest;
			if (bGuestWait)
				++_pApplication->m_nGuestWaits;
			auto EndGuestWait = g_OnScopeExit / [_pApplication, bGuestWait]
				{
					if (bGuestWait)
						--_pApplication->m_nGuestWaits;
				}
			;

			co_await mp_pEnvironmentManager->f_EnsureEnvironmentStarted(pEnvironment);

			// Repeat the wait if a settings change queued a new configuration before the script could start.
			do
			{
				co_await (mp_pEnvironmentManager->f_WaitForEnvironmentAgentConfiguration(pEnvironment) % "Cannot run update script: failed to configure the environment");
			}
			while (pEnvironment->m_nPendingAgentConfigurations);

			// Recheck the application before sending a script. Forced removal can let a different application reuse the guest storage name.
			if (_pApplication->f_IsRemoving() || fp_UpdateLostParent(*_pApplication))
				co_return DMibErrorInstance("Cannot run update script: application '{}' was removed"_f << _pApplication->m_Name);

			// The script can wait for the application, which only starts again after its update has ended
			if (_Script == EUpdateScript_PostLaunch && _pApplication->m_nDependencyRemovals != nDependencyRemovals)
				co_return DMibErrorInstance("Cannot run update script: an application that '{}' depends on was removed"_f << _pApplication->m_Name);

			EnvironmentScript.m_RunAsUser = _pApplication->m_Settings.m_RunAsUser;
			EnvironmentScript.m_RunAsGroup = _pApplication->m_Settings.m_RunAsGroup;
#ifdef DPlatformFamily_Windows
			EnvironmentScript.m_RunAsUserPassword = _pApplication->m_Settings.m_RunAsUserPassword;
#endif
			EnvironmentScript.m_bRunAsUserHasShell = _pApplication->m_Settings.m_bRunAsUserHasShell;

			if (!pEnvironment->m_AgentInterface)
				co_return DMibErrorInstance("Cannot run update script: the agent of environment '{}' disconnected"_f << pEnvironment->m_Name);

			// Closing guest work also refuses the next script from an update already admitted.
			if (pEnvironment->m_bStopping || pEnvironment->m_bStartAbortRequested || pEnvironment->f_GuestWorkClosed())
				co_return DMibErrorInstance("Cannot run update script: environment '{}' is stopping"_f << pEnvironment->m_Name);

			if (mp_State.m_bStoppingApp || mp_Shutdown.f_RefusesLaunches())
				co_return DMibErrorInstance("Cannot run update script: the AppManager is shutting down");

			auto RunningScript = pEnvironment->f_HoldForScript();

			auto ScriptResult = co_await pEnvironment->f_EndWithAgent<void>
				(
					[&]
					{
						return pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_RunScript)
							(fg_Move(EnvironmentScript))
							.f_Timeout(mcp_EnvironmentScriptTimeout + 60.0, "Timed out waiting for the environment to end an update script (1 hour)")
						;
					}
				)
				.f_Wrap()
			;

			if (!ScriptResult)
				co_return DMibErrorInstance(fg_AppManager_SanitizeGuestText(ScriptResult.f_GetExceptionStr(), 512 * 1024));

			co_return {};
		}

		EnvironmentScript.m_RunAsUser = fp_GetRunAsUser(_pApplication->m_Settings);
		EnvironmentScript.m_RunAsGroup = fp_GetRunAsGroup(_pApplication->m_Settings);

#ifdef DPlatformFamily_Windows
		co_return co_await fp_RunBashScript(fg_Move(EnvironmentScript), _pApplication->m_Settings.m_RunAsUserPassword, 0.0, _pApplication, _Script == EUpdateScript_PostLaunch);
#else
		co_return co_await fp_RunBashScript(fg_Move(EnvironmentScript), {}, 0.0, _pApplication, _Script == EUpdateScript_PostLaunch);
#endif
	}
}
