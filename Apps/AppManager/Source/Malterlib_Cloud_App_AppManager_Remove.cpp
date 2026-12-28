// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>
#include <Mib/Cryptography/RandomID>
#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	NConcurrency::TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_Remove(NStr::CStr _Name, CApplicationRemove _Remove)
	{
		co_return co_await f_RemoveInternal(fg_Move(_Name), fg_Move(_Remove), false);
	}

	NConcurrency::TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_RemoveInternal(NStr::CStr _Name, CApplicationRemove _Remove, bool _bForce)
	{
		auto pThis = m_pThis;
		auto Auditor = pThis->f_Auditor();

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationRemove"}};
		Permissions["App"] = {CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", _Name)}.f_Description("Access application {} in AppManager"_f << _Name)};

		auto HasPermissions = co_await (pThis->mp_Permissions.f_HasPermissions("Remove application from AppManager", Permissions) % "Permission denied removing application" % Auditor);

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Application remove, command)", Permissions["Command"]);

		if (!HasPermissions["App"])
			co_return Auditor.f_AccessDenied("(Application remove, app name)", Permissions["App"]);

		auto *pApplication = pThis->mp_Applications.f_FindEqual(_Name);
		if (!pApplication)
			co_return Auditor.f_Exception(fg_Format("No such application '{}'", _Name));

		if (CStr Environment = pThis->mp_pEnvironmentManager->f_FindEnvironmentStoringDataInApplication(_Name); !Environment.f_IsEmpty())
			co_return Auditor.f_Exception(fg_Format("Cannot remove application '{}' because environment '{}' stores its data inside it", _Name, Environment));

		if (CStr Environment = pThis->mp_pEnvironmentManager->f_FindEnvironmentMountingEncryptedStorage(**pApplication); !Environment.f_IsEmpty())
		{
			co_return Auditor.f_Exception
				(
					fg_Format
					(
						"Cannot remove application '{}' because environment '{}' mounts its encrypted storage. Change --container-extra-mounts of the environment first."
						, _Name
						, Environment
					)
				)
			;
		}

		auto pApplicationPtr = *pApplication;

		TCSharedPointer<CEnvironment> pStopEnvironmentAfterRemoval;
		umint nExplicitStartsBeforeRemoval = 0;
		auto StopEnvironmentAfterRemoval = co_await fg_AsyncDestroy
			(
				[pThis, &pStopEnvironmentAfterRemoval, &nExplicitStartsBeforeRemoval]() -> TCFuture<void>
				{
					auto pEnvironment = fg_Move(pStopEnvironmentAfterRemoval);
					umint nExplicitStarts = nExplicitStartsBeforeRemoval;

					if (pEnvironment)
					{
						pThis->mp_pEnvironmentManager->f_StopEnvironmentAfterStorageRemoval(fg_Move(pEnvironment), nExplicitStarts)
							> fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop the environment after removing the application storage")
						;
					}

					co_return {};
				}
			)
		;

		CActorSubscription InProgressScope;
		if (!_bForce)
			InProgressScope = co_await (pThis->fp_SetInProgressWithWait(pApplicationPtr, "Remove") % Auditor);
		else
		{
			if (pApplicationPtr->m_bForceRemoving)
				co_return Auditor.f_Exception(fg_Format("Application '{}' is already being removed", _Name));

			// Forced removal skips the operation wait. File work already dispatched can still write to a directory reused by a later add.
			pApplicationPtr->m_bPreventLaunch_User = true;
			pApplicationPtr->m_bForceRemoving = true;
			pApplicationPtr->f_AbortPendingLaunches();

			// The children stop too, and what waits for their start would otherwise continue at a later start
			for (auto &Child : pApplicationPtr->m_Children)
				Child.f_AbortPendingLaunches();
		}

		TCVector<TCSharedPointer<CApplication>> Stopped;
		auto EndForceRemoving = g_OnScopeExit / [pThis, pApplicationPtr, _bForce, &Stopped]
			{
				if (!_bForce)
					return;

				for (auto &pStopped : Stopped)
					--pStopped->m_nForcedRemovals;

				pApplicationPtr->m_bForceRemoving = false;

				// Launches and updates waited for the end of the removal
				pThis->fp_UpdateApplicationDependencies();
			}
		;

		// Another removal can release the name while this one waits, before it closes the storage
		COnScopeExitShared EndClose;
		if (_bForce && !pApplicationPtr->m_Settings.m_EncryptionStorage.f_IsEmpty())
			EndClose = pThis->fp_RegisterEncryptionClose(_Name);

		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		Stopped = pApplicationPtr->f_CountRemovalInDependents();

		if (_bForce)
		{
			// A launch before the stop would not be noticed by updates that wait for the application
			for (auto &pStopped : Stopped)
				++pStopped->m_nForcedRemovals;

			co_await pThis->fp_AbortWorkOfRemovedApplications(Stopped);
		}

		// Save the launch block before deleting data. If deletion ends early, the application should not launch on its remaining files.
		EStopFlag StopFlags = EStopFlag_CloseEncryption;
		if (_Remove.m_bDeleteApplicationData && pThis->mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(*pApplicationPtr))
			StopFlags |= EStopFlag_PreventLaunchUser;

		auto StopFuture = pApplicationPtr->f_Stop(StopFlags);
		if (_bForce)
			StopFuture = fg_Move(StopFuture).f_Timeout(30.0, "Timed out stopping the application during forced removal");

		auto StopResult = co_await fg_Move(StopFuture).f_Wrap();
		if (CStr StopError = pThis->fp_GetApplicationStopErrors(StopResult, _Name); !StopError.f_IsEmpty())
			Auditor.f_Warning(StopError);

		// Terminate the process while its launcher is still available. A stop that resumes after removal cannot take responsibility for
		// backup or encryption cleanup.
		auto pStopEnvironment = pApplicationPtr->m_pLaunchedEnvironment ? pApplicationPtr->m_pLaunchedEnvironment : pApplicationPtr->m_pStoppingEnvironment;
		bool bLaunchedByHost = pApplicationPtr->m_ProcessLaunch.f_IsOfType<TCActor<CDistributedAppInterfaceLaunchActor>>();
		if (!pStopEnvironment && !bLaunchedByHost)
		{
			// After a restart of the AppManager, the agent can still run an application that the host has not taken over yet
			if (auto *pEnvironment = pThis->mp_pEnvironmentManager->m_Environments.f_FindEqual(pApplicationPtr->m_Settings.m_LaunchEnvironment))
				pStopEnvironment = *pEnvironment;
		}

		bool bLaunchedByAgent = !bLaunchedByHost && pStopEnvironment && pStopEnvironment->m_AgentInterface;
		TCAsyncResult<uint32> AgentStopResult;
		if (_bForce && !StopResult && pApplicationPtr->m_ProcessLaunch.f_IsOfType<TCActor<CDistributedAppInProcessActor>>())
		{
			auto InProcessLaunch = pApplicationPtr->m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInProcessActor>>();

			// Without the deadline, the launcher waits for the stop that is already running
			InProcessLaunch(&CDistributedAppInProcessActor::f_SetDestroyDeadline, NTime::CStopwatch{true}, 5.0)
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to limit the time to end an application in this process")
			;
			co_await fg_Move(InProcessLaunch).f_Destroy().f_Timeout(10.0, "Timed out ending the application").f_Wrap()
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end an application in this process that is removed")
			;
		}

		if (_bForce && !StopResult && (bLaunchedByHost || bLaunchedByAgent))
		{
			if (bLaunchedByHost)
			{
				co_await fg_TempCopy(pApplicationPtr->m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInterfaceLaunchActor>>())
					(&CProcessLaunchActor::f_TerminateProcessTree)
					.f_Timeout(10.0, "Timed out terminating the application")
					.f_Wrap()
					> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to terminate an application that is removed")
				;
			}
			else
			{
				AgentStopResult = co_await pStopEnvironment->f_EndWithAgent<uint32>
					(
						[&]
						{
							return pStopEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_TerminateApplication)
								(_Name)
								.f_Timeout(20.0, "Timed out terminating the application in its environment")
							;
						}
					)
					.f_Wrap()
				;
				if (!AgentStopResult)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to terminate an application that is removed: {}", AgentStopResult.f_GetExceptionStr());
			}

			NTime::CStopwatch Waited{true};
			constexpr fp64 c_MaxWait = 10.0;
			while (pApplicationPtr->m_bPendingStop)
			{
				fp64 TimeLeft = c_MaxWait - Waited.f_GetTime();
				if (TimeLeft < 0.001)
					break;

				co_await pApplicationPtr->m_OnStops.f_Insert().f_Future().f_Timeout(TimeLeft, "Timed out waiting for the stop of the application").f_Wrap()
					> fg_LogWarning("Malterlib/Cloud/AppManager", "Waiting for the application stop failed during forced removal")
				;
			}
		}

		if (_bForce && !StopResult && pApplicationPtr->m_bEncryptionOpened && !pApplicationPtr->m_bStopClosesEncryption)
		{
			pApplicationPtr->m_bStopClosesEncryption = true;

			if (pApplicationPtr->m_BackupClient)
			{
				co_await fg_Move(pApplicationPtr->m_BackupClient).f_Destroy().f_Timeout(10.0, "Timed out stopping the backup").f_Wrap()
					> fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop the application's backup during forced removal")
				;
			}

			auto CloseResult = co_await pApplicationPtr->f_CloseEncryption(0).f_Timeout(30.0, "Timed out closing the encrypted storage").f_Wrap();
			pApplicationPtr->m_bStopClosesEncryption = false;

			if (!CloseResult)
				Auditor.f_Warning(fg_Format("Encrypted storage for application '{}' may still be open. {}", _Name, CloseResult.f_GetExceptionStr()));
		}

		if (AgentStopResult)
			StopResult = fg_Move(AgentStopResult);

		// The stop can have failed because the launch block was not saved, and the application must not launch on partially deleted files
		if (_bForce && _Remove.m_bDeleteApplicationData)
			co_await (pThis->fp_UpdateApplicationJson(pApplicationPtr) % "Failed to save that the application must not be launched" % Auditor);

		pApplication = pThis->mp_Applications.f_FindEqual(_Name);
		if (!pApplication || *pApplication != pApplicationPtr)
			co_return Auditor.f_Exception(fg_Format("Application '{}' was removed while it stopped", _Name));

		// Recheck that the application does not hold environment storage because a new environment can select it during the stop.
		if (CStr Environment = pThis->mp_pEnvironmentManager->f_FindEnvironmentStoringDataInApplication(_Name); !Environment.f_IsEmpty())
			co_return Auditor.f_Exception(fg_Format("Cannot remove application '{}' because environment '{}' stores its data inside it", _Name, Environment));

		if (CStr Environment = pThis->mp_pEnvironmentManager->f_FindEnvironmentMountingEncryptedStorage(*pApplicationPtr); !Environment.f_IsEmpty())
		{
			co_return Auditor.f_Exception
				(
					fg_Format
					(
						"Cannot remove application '{}' because environment '{}' mounts its encrypted storage. Change --container-extra-mounts of the environment first."
						, _Name
						, Environment
					)
				)
			;
		}

		auto pRemoteStorageEnvironment = pThis->mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(*pApplicationPtr);

		// Keep guest storage if the application may still be using it.
		if (_Remove.m_bDeleteApplicationData && !StopResult && pRemoteStorageEnvironment)
			co_return Auditor.f_Exception(fg_Format("Application '{}' did not stop, so it and its files in the environment storage are kept", _Name));

		CStr StorageError;
		if (_Remove.m_bDeleteApplicationData)
		{
			if (pRemoteStorageEnvironment)
			{
				pStopEnvironmentAfterRemoval = pRemoteStorageEnvironment;
				nExplicitStartsBeforeRemoval = pRemoteStorageEnvironment->m_nExplicitStarts;
			}

			auto RemoveStorageResult = co_await pThis->mp_pEnvironmentManager->f_RemoveApplicationEnvironmentStorage(pApplicationPtr).f_Wrap();
			if (!RemoveStorageResult && !_bForce)
			{
				co_return Auditor.f_Exception
					(
						fg_Format("Failed to remove the application storage in the environment, so application '{}' is kept for a retry: {}", _Name, RemoveStorageResult.f_GetExceptionStr())
					)
				;
			}
			else if (!RemoveStorageResult)
			{
				StorageError = fg_Format
					(
						"Application '{}' was removed, but it is not confirmed that its files in the environment were deleted: {}\n"
						"To delete them, add an application with the same name with --force-install and remove it with --delete-application-data."
						, _Name
						, RemoveStorageResult.f_GetExceptionStr()
					)
				;
			}
		}

		pApplication = pThis->mp_Applications.f_FindEqual(_Name);
		if (!pApplication || *pApplication != pApplicationPtr)
			co_return Auditor.f_Exception(fg_Format("Application '{}' was removed while its storage was removed", _Name));

		// Tell the agent to stop a surviving process before a later add can reuse the name. A suspended stop can otherwise return after the
		// old entry is gone.
		auto pLaunchedEnvironment = pApplicationPtr->m_pLaunchedEnvironment ? pApplicationPtr->m_pLaunchedEnvironment : pApplicationPtr->m_pStoppingEnvironment;

		// A launch that is stuck would keep the initial startup from finishing, which automatic updates wait for after a self-update
		pThis->mp_PendingAutoLaunches -= fg_Exchange(pApplicationPtr->m_nPendingAutoLaunches, umint(0));
		for (auto &Child : pApplicationPtr->m_Children)
			pThis->mp_PendingAutoLaunches -= fg_Exchange(Child.m_nPendingAutoLaunches, umint(0));

		(*pApplication)->f_Delete();
		pThis->mp_Applications.f_Remove(_Name);

		// End backup here if the stop is still waiting so it cannot continue against a new application with the same name.
		if (pApplicationPtr->m_BackupClient)
			fg_Move(pApplicationPtr->m_BackupClient).f_Destroy() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop the backup of a removed application");

		if (pLaunchedEnvironment && pLaunchedEnvironment->m_AgentInterface)
		{
			pThis->mp_pEnvironmentManager->f_StopLateEnvironmentLaunch(_Name, pLaunchedEnvironment, "Failed to stop an application after its forced removal")
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop an application after its forced removal")
			;
		}

		pThis->fp_OnAppUpdateInfoChange();

		// Recheck dependencies explicitly because forced removal skips the application operation that normally triggers the check.
		if (_bForce)
			pThis->fp_UpdateApplicationDependencies();

		pThis->fp_SendRemovedAppToRemoteAppManagers(pApplicationPtr);
		pThis->fp_SendAppChange_Removed(*pApplicationPtr);
		pThis->fp_UpdateLimits();

		if (auto *pApplicationsState = pThis->mp_State.m_StateDatabase.m_Data.f_GetMember("Applications"))
		{
			if (pApplicationsState->f_GetMember(_Name))
				pApplicationsState->f_RemoveMember(_Name);
		}

		co_await pThis->mp_pRebootPrevention->f_RemoveApplication(_Name);

		auto SaveResult = co_await pThis->mp_State.m_StateDatabase.f_Save().f_Wrap();
		if (!SaveResult)
		{
			CStr Error = "Failed to save state: {}"_f << SaveResult.f_GetExceptionStr();
			if (!StorageError.f_IsEmpty())
				Error += "\n" + StorageError;

			co_return Auditor.f_Exception(Error);
		}

		if (pRemoteStorageEnvironment && !_Remove.m_bDeleteApplicationData)
			Auditor.f_Info(fg_Format("Removed application '{}' and kept its storage in environment '{}'", _Name, pRemoteStorageEnvironment->m_Name));
		else
			Auditor.f_Info(fg_Format("Removed application '{}'", _Name));

		co_await fg_Move(DestroyInProgress);
		co_await pThis->fp_SyncNotifications(_Name);

		if (!StorageError.f_IsEmpty())
			co_return Auditor.f_Exception(StorageError);

		co_return {};
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_RemoveApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr ApplicationName = _Params["Name"].f_String();
		bool bForce = _Params.f_GetMemberValue("Force", false).f_Boolean();

		CAppManagerInterface::CApplicationRemove Remove;
		Remove.m_bDeleteApplicationData = _Params.f_GetMemberValue("DeleteApplicationData", false).f_Boolean();

		CStr KeptStorageEnvironment;
		if (auto *pApplication = mp_Applications.f_FindEqual(ApplicationName); pApplication && !Remove.m_bDeleteApplicationData)
		{
			if (auto pEnvironment = mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(**pApplication))
				KeptStorageEnvironment = pEnvironment->m_Name;
		}

		if (!bForce)
			fp_ReportInProgress(_pCommandLine, ApplicationName);

		co_await mp_AppManagerInterface.m_Actor(&CAppManagerInterfaceImplementation::f_RemoveInternal, ApplicationName, Remove, bForce);

		if (!KeptStorageEnvironment.f_IsEmpty())
		{
			co_await _pCommandLine->f_StdOut
				(
					"Kept the files of application '{}' in environment '{}'. Adding an application with the same name needs --force-install, which\n"
					"reuses them. To delete them, add it with --force-install and remove it with --delete-application-data.\n"_f
					<< ApplicationName
					<< KeptStorageEnvironment
				)
			;
		}

		co_return 0;
	}
}
