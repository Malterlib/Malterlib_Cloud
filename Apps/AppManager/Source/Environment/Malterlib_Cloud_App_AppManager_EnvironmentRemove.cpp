// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>
#include <Mib/File/FileBeneath>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	// Reserve removal in the same actor turn as this check.
	CStr CAppManagerActor::CEnvironmentManager::fp_CheckEnvironmentRemoval(CEnvironment const &_Environment, bool _bDeleteApplicationData)
	{
		for (auto &pApplication : mp_pThis->mp_Applications)
		{
			if (pApplication->m_Settings.m_LaunchEnvironment != _Environment.m_Name)
				continue;

			// Require removal of the application entry for guest-managed storage because a settings change cannot move its files.
			CStr Step = "Change the application settings first.";
			if (fp_EnvironmentUsesRemoteStorage(_Environment))
				Step = "Remove the application first. Its files stay in the environment unless it is removed with --delete-application-data.";

			return "Environment '{}' is used by application '{}'. {}"_f << _Environment.m_Name << pApplication->m_Name << Step;
		}

		if (_Environment.m_bRemoving)
			return fg_Format("Environment '{}' is already being removed", _Environment.m_Name);

		// Refuse removal during a replacement that can still act on the container name.
		if (_Environment.m_bReplacingContainerAfterPull)
			return fg_Format("Environment '{}' is being replaced after a pull", _Environment.m_Name);

		// Check both leases because downloads can hold host staging storage before an add reserves its install.
		if (_Environment.m_nPendingInstalls || _Environment.m_nHostStagings)
			return fg_Format("Applications are being installed in environment '{}'", _Environment.m_Name);

		if (_Environment.m_bWindowOpen)
			return fg_Format("Close the window of environment '{}' before removing it", _Environment.m_Name);

		// Keep the data-removal flag until deletion succeeds. A runtime can continue removing a named volume after its client exits.
		if (_Environment.m_bDataRemovalStarted && !_bDeleteApplicationData)
			return fg_Format("A removal of environment '{}' deleted part of its data. Remove it again with --delete-application-data.", _Environment.m_Name);

		return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_DeleteRemovedEnvironmentData(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		bool bContainer = _pEnvironment->m_Settings.f_Traits().m_bHasContainer;

		auto fStopping = [this]
			{
				return mp_pThis->mp_State.m_bStoppingApp;
			}
		;

		// A retained Colima backing image can share a host directory with a later environment of another type. If the image exists, mark
		// the shared VM configuration stale before cleaning up storage. Cleanup can retain the image and its parent directories.
		bool bForgetShares = f_UsesColimaSystem(_pEnvironment);
		if (!bForgetShares && mp_ColimaSystem)
		{
			auto BlockingActorCheckout = fg_BlockingActor();
			bForgetShares = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [Image = CStr(fp_GetEnvironmentDataDirectory(*_pEnvironment) / "DataDisk.img")]
					{
						return CFile::fs_FileExists(Image, EFileAttrib_File);
					}
				)
			;
		}

		if (bForgetShares && !fStopping())
			co_await mp_ColimaSystem(&CColimaSystemActor::f_ForgetShares, fp_GetColimaConfig());

		if (bContainer && !fStopping())
			co_await fp_RemoveEnvironmentDataVolume(_pEnvironment);

		bool bStorageDeleted = co_await fp_RunEnvironmentDataDeletion
			(
				_pEnvironment
				, [this, _pEnvironment]
				{
					return fp_DeleteEnvironmentStorage(_pEnvironment);
				}
			)
		;

		if (!bStorageDeleted && (fStopping() || mp_pThis->mp_Shutdown.f_RefusesLaunches()))
		{
			if (_pEnvironment->m_bDataRemovalStarted)
			{
				co_return DMibErrorInstance
					(
						fg_Format
						(
							"The AppManager is stopping, so the application data of environment '{}' can be partly deleted. Remove the environment"
							" again with --delete-application-data to finish deleting it."
							, _pEnvironment->m_Name
						)
					)
				;
			}

			co_return DMibErrorInstance(fg_Format("The AppManager is stopping, so the application data of environment '{}' is kept", _pEnvironment->m_Name));
		}

		co_return {};
	}

	// Keep storage by default. A later environment with the same name and storage location can reuse it.
	auto CAppManagerActor::CEnvironmentManager::f_RemoveEnvironment
		(
			CStr _Name
			, bool _bDeleteApplicationData
			, TCFunction<void (CStr const &_Info)> _fOnInfo
			, CCallingHostInfo _CallingHostInfo
		)
		-> TCFuture<void>
	{
		auto Auditor = mp_pThis->f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentRemove"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_pThis->mp_Permissions.f_HasPermissions("Remove environment from AppManager", Permissions, _CallingHostInfo) % "Permission denied removing environment" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment remove, command)", Permissions["Command"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment remove, environment name)", Permissions["Environment"]);

		auto *pFindEnvironment = m_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			co_return Auditor.f_Exception(fg_Format("No such environment '{}'", _Name));

		// Check access to the Colima environments running or starting at this point. A later VM restart selects its own stop list.
		if (f_UsesColimaSystem(*pFindEnvironment))
		{
			auto pCheckedEnvironment = *pFindEnvironment;

			co_await f_CheckEnvironmentRestartAccess
				(
					f_RunningColimaEnvironmentNames(_Name)
					, "Restart environments to stop sharing the directories of a colima environment in AppManager"
					, _CallingHostInfo
				)
			;

			// Recheck environment identity after authorization because the name can have been removed and re-added.
			pFindEnvironment = m_Environments.f_FindEqual(_Name);
			if (!pFindEnvironment || *pFindEnvironment != pCheckedEnvironment)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed while access was checked", _Name));
		}

		auto pEnvironment = *pFindEnvironment;

		if (CStr Error = fp_CheckEnvironmentRemoval(*pEnvironment, _bDeleteApplicationData); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		// Clear the removal flag before retrying dependency processing so a failed removal can leave an automatic environment eligible to
		// start.
		auto UpdateDependencies = g_OnScopeExit / [this]
			{
				if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
					mp_pThis->fp_UpdateApplicationDependencies();
			}
		;

		pEnvironment->m_bRemoving = true;
		auto ClearRemoving = g_OnScopeExit / [pEnvironment]
			{
				pEnvironment->m_bRemoving = false;
			}
		;

		// Cancel the instance's pending startup before waiting for idle. Otherwise image setup can continue while removal waits.
		if (pEnvironment->m_bStarting)
			pEnvironment->f_AbortInstanceStart();

		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
		auto UpdateAdmissionClosed = co_await
			(
				fp_CloseUpdateAdmissionWhenIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment operations" % Auditor
			)
		;

		bool bContainer = pEnvironment->m_Settings.f_Traits().m_bHasContainer;

		// Require the encrypted parent to be open, and keep it open until the data is deleted. The files would remain in closed storage.
		CEnvironmentLease StorageUse;
		if (_bDeleteApplicationData)
		{
			CStr StorageError;
			CAppManagerInterface::EStatusSeverity StorageSeverity;
			if (!f_EnvironmentStorageReady(*pEnvironment, StorageError, StorageSeverity))
				co_return Auditor.f_Exception(fg_Format("Cannot delete the data of environment '{}': {}", _Name, StorageError));

			StorageUse = pEnvironment->f_HoldForHostStaging();
		}

		// The managed runtime may not yet be ready during removal after AppManager restarts.
		co_await (fp_StopEnvironmentInternal(pEnvironment) % "Failed to stop environment" % Auditor);

		CActorSubscription ContainerSystemUse;
		if (bContainer && (!pEnvironment->m_InstanceState.m_ContainerFingerprint.f_IsEmpty() || _bDeleteApplicationData || pEnvironment->m_bDataRemovalStarted))
			ContainerSystemUse = co_await (fp_EnsureContainerSystem(pEnvironment) % "Failed to start the container system" % Auditor);

		if (bContainer)
			co_await (fp_RemoveEnvironmentContainer(pEnvironment) % "Failed to remove the container" % Auditor);

		bool bEarlierDataRemoval = pEnvironment->m_bDataRemovalStarted;

		if (_bDeleteApplicationData)
		{
			auto DeleteResult = co_await fp_DeleteRemovedEnvironmentData(pEnvironment).f_Wrap();
			if (!DeleteResult)
				co_return Auditor.f_Exception(fg_AppManager_SanitizeGuestError(DeleteResult.f_GetExceptionStr(), 16 * 1024));

			StorageUse.f_Release();
		}
		else if (fp_EnvironmentUsesRemoteStorage(*pEnvironment))
		{
			_fOnInfo
				(
					"Kept the application data of environment '{}'. To delete it, add the environment again with the same settings and --auto-start=false, and remove it with"
					" --delete-application-data."_f
					<< _Name
				)
			;
		}

		// Remove the old cleanup container before dropping the environment record and its start guard.
		if (bContainer && bEarlierDataRemoval)
		{
			co_await
				(
					fp_GetContainer(*pEnvironment)(&CContainerActor::f_RemoveNamed, fp_GetContainerDataOptions(*pEnvironment).m_CleanupContainerName)
					% "Failed to remove the container deleting the data"
					% Auditor
				)
			;
		}

		// Save before dropping the environment so that a failed removal can be repeated
		if (auto *pEnvironmentsState = mp_pThis->mp_State.m_StateDatabase.m_Data.f_GetMember("Environments"))
		{
			if (pEnvironmentsState->f_GetMember(_Name))
				pEnvironmentsState->f_RemoveMember(_Name);
		}

		pEnvironment->m_bRemovedFromState = true;
		auto SaveResult = co_await mp_pThis->mp_State.m_StateDatabase.f_Save().f_Wrap();
		if (!SaveResult)
		{
			pEnvironment->m_bRemovedFromState = false;
			fp_WriteEnvironmentJson(*pEnvironment);

			// Another save can have stored the removal meanwhile
			mp_pThis->mp_State.m_StateDatabase.f_Save() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to save the restored environment state");

			co_return Auditor.f_Exception("Failed to save state: {}"_f << SaveResult.f_GetExceptionStr());
		}

		// Publish a final status before removing the environment because the sensor retains its last report.
		co_await f_SetEnvironmentSensorStatus(pEnvironment, "Removed", CAppManagerInterface::EStatusSeverity_None).f_Timeout(10.0, "Timed out reporting the status").f_Wrap()
			> fg_LogError("Malterlib/Cloud/AppManager", "Failed to report environment sensor status")
		;

		pEnvironment->m_bDeleted = true;
		m_Environments.f_Remove(_Name);

		mp_RemovingEnvironmentNames[_Name];
		auto EndNameRemoval = g_OnScopeExit / [this, _Name]
			{
				mp_RemovingEnvironmentNames.f_Remove(_Name);
			}
		;

		co_await fp_RemoveEnvironmentListen(pEnvironment).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to remove environment listen");

		fp_UnregisterEnvironmentPermissions(pEnvironment) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to unregister environment permissions");

		_fOnInfo(fg_Format("Environment '{}' was successfully removed", _Name));
		Auditor.f_Info(fg_Format("Removed environment '{}'", _Name));

		co_return {};
	}

	// Save the data-removal flag before deleting storage so the environment cannot start with partially deleted files.
	TCFuture<bool> CAppManagerActor::CEnvironmentManager::fp_RunEnvironmentDataDeletion(TCSharedPointer<CEnvironment> _pEnvironment, TCFunctionMovable<TCFuture<bool> ()> _fDelete)
	{
		if (fp_RefusesDataDeletion())
			co_return false;

		bool bSetGuard = !_pEnvironment->m_bDataRemovalStarted;
		if (bSetGuard)
		{
			_pEnvironment->m_bDataRemovalStarted = true;

			// If saving the flag fails before deletion, restore the previous startable state.
			auto SaveResult = co_await fp_UpdateEnvironmentJson(_pEnvironment).f_Wrap();
			if (!SaveResult)
			{
				_pEnvironment->m_bDataRemovalStarted = false;
				if (!_pEnvironment->m_bDeleted)
				{
					fp_WriteEnvironmentJson(*_pEnvironment);
					mp_pThis->mp_State.m_StateDatabase.f_Save() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to save the restored environment state");
				}

				co_return DMibErrorInstance("Failed to save environment state: {}"_f << SaveResult.f_GetExceptionStr());
			}
		}

		bool bDeleted = false;
		if (!fp_RefusesDataDeletion())
			bDeleted = co_await _fDelete();

		if (bDeleted || !bSetGuard)
			co_return bDeleted;

		_pEnvironment->m_bDataRemovalStarted = false;
		co_await (fp_UpdateEnvironmentJson(_pEnvironment) % "Failed to save environment state");

		co_return false;
	}

	// Delete host-owned environment storage after stopping the instance. Other environments may still keep the shared runtime and its
	// mounts active.
	TCFuture<bool> CAppManagerActor::CEnvironmentManager::fp_DeleteEnvironmentStorage(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (mp_pThis->mp_State.m_bStoppingApp)
			co_return false;

		CStr StorageDirectory = f_GetEnvironmentStorageDirectory(*_pEnvironment);

		TCSet<CStr> KeptEntries;
		if (!_pEnvironment->m_Settings.f_Traits().m_bHasContainer)
			KeptEntries["Data/Root"]; // The application data of a Docker environment on Linux
		if (!f_UsesColimaSystem(_pEnvironment))
			KeptEntries["Data/DataDisk.img"];
		if (_pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_VM)
			KeptEntries["DataDisk.img"];

		auto BlockingActorCheckout = fg_BlockingActor();

		co_return co_await
			(
				(
					g_Dispatch(BlockingActorCheckout) / [StorageDirectory, KeptEntries = fg_Move(KeptEntries), pAbort = mp_pThis->mp_pAbortFileReplacements]() -> bool
					{
						if (pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
							return false;

						if (!CFile::fs_FileExists(StorageDirectory, EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link))
							return false;

						bool bCheckPassed = false;
						bool bAbortedBeforeDeletion = false;
						auto fCheckAbort = [&]
							{
								if (!pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
								{
									bCheckPassed = true;
									return;
								}

								bAbortedBeforeDeletion = !bCheckPassed;
								DMibError
									(
										"The AppManager is stopping, so the application data can be partly deleted. Remove the environment again with "
										"--delete-application-data to finish deleting it."
									)
								;
							}
						;

						try
						{
#ifndef DPlatformFamily_Windows
							if (CFile::fs_FileExists(StorageDirectory, EFileAttrib_Directory))
							{
								if (fg_AppManager_DeleteEnvironmentFiles(StorageDirectory, KeptEntries, fCheckAbort))
								{
									DMibLogWithCategory
										(
											Malterlib/Cloud/AppManager
											, Warning
											, "Kept the data that an environment of another type or container runtime left in '{}'"
											, StorageDirectory
										)
									;

									return true;
								}
							}
#endif
							fCheckAbort();
						}
						catch (NException::CException const &)
						{
							if (bAbortedBeforeDeletion)
								return false;

							throw;
						}

						if (CFile::fs_FileExists(StorageDirectory, EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link))
							CFile::fs_DeleteDirectoryRecursive(StorageDirectory);

						return true;
					}
				)
				% "Failed to delete the environment storage"
			)
		;
	}
}
