// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
#ifdef DPlatformFamily_Linux
	static constexpr ch8 const gc_SetupEncryptionScript[] =
		{
#	embed "Malterlib_Cloud_App_AppManager_Encryption_Common.sh"
			,
#	embed "Malterlib_Cloud_App_AppManager_Encryption_SetupLinux.sh"
			, '\0'
		}
	;
	static constexpr ch8 const gc_OpenEncryptionScript[] =
		{
#	embed "Malterlib_Cloud_App_AppManager_Encryption_Common.sh"
			,
#	embed "Malterlib_Cloud_App_AppManager_Encryption_OpenLinux.sh"
			, '\0'
		}
	;
	static constexpr ch8 const gc_CloseEncryptionScript[] =
		{
#	embed "Malterlib_Cloud_App_AppManager_Encryption_Common.sh"
			,
#	embed "Malterlib_Cloud_App_AppManager_Encryption_CloseLinux.sh"
			, '\0'
		}
	;
#endif

	void CAppManagerActor::fp_AppEncryptionStateChanged(TCSharedPointer<CApplication> const &_pApplication, bool _bEncrypted)
	{
		_pApplication->m_bEncryptionOpened = _bEncrypted;

		// Automatic updates skip the applications of environments whose storage is closed or closing without rescheduling
		if (_bEncrypted)
			mp_bPendingAutoUpdate = true;

		fp_UpdateApplicationDependencies();
	}

	TCFuture<void> CAppManagerActor::fp_ChangeEncryption(TCSharedPointer<CApplication> _pApplication, EEncryptOperation _Operation, bool _bForceOverwrite)
	{
		auto pEncryptionApplication = _pApplication;
		if (pEncryptionApplication->f_IsChildApp())
		{
			if (!pEncryptionApplication->m_pParentApplication)
				co_return DMibErrorInstance("Cannot change encryption because parent application is missing");
			if (_Operation == EEncryptOperation_Setup)
				co_return {}; // Parent application already set up
			else if (_Operation == EEncryptOperation_Close)
				co_return {}; // Don't close until main application closes

			pEncryptionApplication = fg_Explicit(pEncryptionApplication->m_pParentApplication);
		}

		if (pEncryptionApplication->m_Settings.m_EncryptionStorage.f_IsEmpty())
			co_return {};

#if !defined(DPlatformFamily_Linux)
		co_return DMibErrorInstance("Encryption is not supported on this platform");
#else
		if (_Operation == EEncryptOperation_Open)
		{
			if (pEncryptionApplication->m_bEncryptionOpened)
				co_return {};
		}

		CSymmetricKey Key;

		auto ClosingEncryption = g_OnScopeExit / [pEncryptionApplication]
			{
				pEncryptionApplication->m_bClosingEncryption = false;
			}
		;

		if (_Operation == EEncryptOperation_Close)
		{
			// f_CloseEncryption clears the flag: it resumes in a later turn of the actor, and after a failed close only knows whether the storage
			// is open once it has checked whether it is still mounted.
			ClosingEncryption.f_Clear();
			pEncryptionApplication->m_bClosingEncryption = true;

			// The stops below share one guest deadline. From that deadline the closure refuses new agent updates and file applies in every
			// environment the close can stop, so an environment that the stops reach after a slow stop of another can't admit an update that its
			// own stop then interrupts at once.
			fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
			TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
			pFileApplyClosure->m_Deadline = GuestDeferralsEnd;

			CStr Directory = pEncryptionApplication->f_GetDirectory();

			// Bind mounts remain in the container's namespace and keep the encrypted device busy.
			auto fMountsStorage = [&](CEnvironment const &_Environment)
				{
					if (_Environment.m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Container)
						return false;

					for (auto &Mount : _Environment.m_ContainerMounts)
					{
						if (fg_AppManager_PathsOverlap(Mount, Directory))
							return true;
					}

					return false;
				}
			;

			// A forced stop marks the environment stopped and detaches the guest before attempting to terminate its container or an
			// AppManager-owned VM. The guest can still hold the storage while force-stop is in progress.
			{
				TCVector<TCSharedPointer<CEnvironment>> ForceStoppingEnvironments;
				for (auto &pEnvironment : mp_Environments)
				{
					if (pEnvironment->m_bForceStopping)
						ForceStoppingEnvironments.f_Insert(fg_TempCopy(pEnvironment));
				}

				for (auto &pEnvironment : ForceStoppingEnvironments)
				{
					if (pEnvironment->m_bForceStopping)
						co_await pEnvironment->m_OnForceStopFinished.f_Insert().f_Future();
				}
			}

			// Stop environments that store data under this application or any of its children so they release the storage before unmounting.
			{
				TCVector<TCSharedPointer<CEnvironment>> ConfinedEnvironments;
				for (auto &pEnvironment : mp_Environments)
				{
					auto *pParent = mp_Applications.f_FindEqual(pEnvironment->m_Settings.m_ParentApplication);
					if
					(
						pEnvironment->m_Settings.m_ParentApplication == pEncryptionApplication->m_Name
						|| (pParent && (*pParent)->m_Settings.m_ParentApplication == pEncryptionApplication->m_Name)
					)
					{
						ConfinedEnvironments.f_Insert(fg_TempCopy(pEnvironment));
					}

					if (fMountsStorage(*pEnvironment))
						pFileApplyClosure->f_AddEnvironment(pEnvironment);
				}

				for (auto &pEnvironment : ConfinedEnvironments)
					pFileApplyClosure->f_AddEnvironment(pEnvironment);

				// Closing encryption waits for agent OS updates and guest file applies, without waiting for application idle state.
				for (auto &pEnvironment : ConfinedEnvironments)
				{
					if (pEnvironment->f_IsStarted() || pEnvironment->m_bStarting || pEnvironment->m_bStopping)
						co_await (fp_StopEnvironmentAfterAgentUpdates(pEnvironment, GuestDeferralsEnd) % "Failed to stop environment before closing encryption");
				}

				// An add or update that writes the files of an application into the storage on the host resolves the paths by name, so its writes
				// would land on the unencrypted mount point once the storage is unmounted. Shutdown aborts those writes, and when one still runs at
				// the graceful deadline the storage stays open. Shutdown wakes a wait that began before it, which then waits only until that deadline.
				for (auto &pEnvironment : ConfinedEnvironments)
				{
					while (pEnvironment->m_nHostStagings)
					{
						auto StagingsEnded = pEnvironment->m_OnHostStagingsEnded.f_Insert().f_Future();
						if (mp_bStoppingApp)
						{
							co_await
								(
									fg_Move(StagingsEnded).f_Timeout(fp_ShutdownGracefulTimeLeft(), "Timed out waiting for the staging of applications on the host")
									% "Not closing encryption while applications are staged into its storage"
								)
							;
						}
						else
							co_await fg_Move(StagingsEnded);
					}
				}
			}

			// Containers that mount the storage stay stopped until it opens again.
			{
				TCVector<TCSharedPointer<CEnvironment>> MountingEnvironments;
				for (auto &pEnvironment : mp_Environments)
				{
					if (!pEnvironment->f_IsStarted() && !pEnvironment->m_bStarting && !pEnvironment->m_bStopping)
						continue;

					if (fMountsStorage(*pEnvironment))
					{
						pFileApplyClosure->f_AddEnvironment(pEnvironment);
						MountingEnvironments.f_Insert(fg_TempCopy(pEnvironment));
					}
				}

				for (auto &pEnvironment : MountingEnvironments)
					co_await (fp_StopEnvironmentAfterAgentUpdates(pEnvironment, GuestDeferralsEnd) % "Failed to stop environment before closing encryption");
			}

			if (pEncryptionApplication->m_DirectoryMonitorSubscription)
				co_await fg_Exchange(pEncryptionApplication->m_DirectoryMonitorSubscription, nullptr)->f_Destroy();
		}
		else
		{
			if (mp_KeyManagerSubscription.m_Actors.f_IsEmpty())
				co_return DMibErrorInstance("No key managers are connected, so key cannot be generated");

			auto &KeyManagerInfo = *mp_KeyManagerSubscription.m_Actors.f_FindAny();
			static constexpr umint c_KeyBits = 512;
			Key = co_await KeyManagerInfo.m_Actor.f_CallActor(&CKeyManager::f_RequestKey)(pEncryptionApplication->m_Name, c_KeyBits / 8);

			// The stops of the shutdown skip the close of storage that isn't open yet, so storage whose key arrives after the shutdown began
			// is neither set up nor opened. A setup or open script that already runs when the shutdown begins finishes, and leaves the storage
			// open when AppManager exits.
			if (mp_State.m_bStoppingApp || mp_bStoppingApp || mp_bLaunchesEndedAtShutdown)
			{
				co_return DMibErrorInstance
					(
						"The AppManager is shutting down, so the encrypted storage of '{}' is not {}"_f
						<< pEncryptionApplication->m_Name
						<< (_Operation == EEncryptOperation_Setup ? "set up" : "opened")
					)
				;
			}
		}

		CStr UniqueName = CHash_SHA256::fs_DigestFromData(mp_State.m_RootDirectory.f_GetStr(), mp_State.m_RootDirectory.f_GetLen()).f_GetString().f_Left(8);

		CStr DeviceName;
		if (mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("UniqueEncriptionDeviceName", true).f_Boolean())
			DeviceName = "enc_{}_{}"_f << UniqueName << pEncryptionApplication->m_Name.f_LowerCase();
		else
			DeviceName = "enc_{}"_f << pEncryptionApplication->m_Name.f_LowerCase();

		CStr ZPoolName;
		if (mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("UniqueZPoolName", false).f_Boolean())
			ZPoolName = "zpool_{}_{}"_f << UniqueName << pEncryptionApplication->m_Name.f_LowerCase();
		else
			ZPoolName = "zpool_{}"_f << pEncryptionApplication->m_Name.f_LowerCase();

		TCMap<CStr, CStr> Environment;
		Environment["MibCloudApp_EncryptionStorage"] = pEncryptionApplication->m_Settings.m_EncryptionStorage;
		Environment["MibCloudApp_EncryptionFileSystem"] = pEncryptionApplication->m_Settings.m_EncryptionFileSystem;
		Environment["MibCloudApp_DeviceName"] = DeviceName;
		Environment["MibCloudApp_ZPoolName"] = ZPoolName;
		Environment["MibCloudApp_MountPoint"] = pEncryptionApplication->f_GetDirectory();
		if (_Operation == EEncryptOperation_Setup && _bForceOverwrite)
			Environment["MibCloudApp_ForceOverwrite"] = "1";

		ch8 const *pScript = nullptr;
		ch8 const *pDesc = nullptr;

		switch (_Operation)
		{
		case EEncryptOperation_Setup:
			pScript = gc_SetupEncryptionScript;
			pDesc = "SetupEncryption";
			break;
		case EEncryptOperation_Open:
			pScript = gc_OpenEncryptionScript;
			pDesc = "OpenEncryption";
			break;
		case EEncryptOperation_Close:
			pScript = gc_CloseEncryptionScript;
			pDesc = "CloseEncryption";
			break;
		default: DNeverGetHere; break;
		}

		co_await
			(
				fp_RunBashScript
				(
					pScript
					, pDesc
					, fg_Move(Environment)
					, [Key](NMib::NStr::CStr const &_Output, TCActor<CProcessLaunchActor> const &_LaunchActor)
					{
						if (_Output == "PROVIDE KEY")
							_LaunchActor(&CProcessLaunchActor::f_SendStdInBinary, CIOByteVector::fs_AllowInsecureConversion(Key)).f_DiscardResult();
					}
					, TCLimitsInt<uint32>::mc_Max
				)
				% "Failed to change encryption"
			)
		;

		if (_Operation == EEncryptOperation_Open || _Operation == EEncryptOperation_Setup)
		{
			CHostMonitor::CMonitorPathOptions PathOptions;
			PathOptions.m_Path = pEncryptionApplication->f_GetDirectory();
			if (mp_HostMonitor)
				pEncryptionApplication->m_DirectoryMonitorSubscription = co_await mp_HostMonitor(&CHostMonitor::f_MonitorPath, PathOptions);

			fp_AppEncryptionStateChanged(pEncryptionApplication, true);
		}
		else if (_Operation == EEncryptOperation_Close)
			fp_AppEncryptionStateChanged(pEncryptionApplication, false);

		co_return {};
#endif
	}
}
