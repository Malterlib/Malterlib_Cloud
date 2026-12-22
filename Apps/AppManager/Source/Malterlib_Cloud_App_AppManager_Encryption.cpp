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

		if (_bEncrypted && !mp_pEnvironmentManager->m_Environments.f_IsEmpty())
			mp_bPendingAutoUpdate = true;

		fp_UpdateApplicationDependencies();
	}

#ifdef DPlatformFamily_Linux
	bool CAppManagerActor::fsp_EnvironmentMountsDirectory(CEnvironment const &_Environment, CStr const &_Directory)
	{
		if (!_Environment.m_Settings.f_Traits().m_bReportsMounts)
			return false;

		for (auto &Mount : _Environment.m_InstanceState.m_ContainerMounts)
		{
			if (fg_AppManager_PathsOverlap(Mount, _Directory))
				return true;
		}

		return false;
	}

	TCFuture<void> CAppManagerActor::fp_CloseEncryption_ReleaseStorage(TCSharedPointer<CApplication> _pApplication)
	{
		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;

		CStr Directory = _pApplication->f_GetDirectory();

		auto fUsesStorage = [&](CEnvironment const &_Environment)
			{
				if (_Environment.m_Settings.m_ParentApplication == _pApplication->m_Name)
					return true;

				auto *pParent = mp_Applications.f_FindEqual(_Environment.m_Settings.m_ParentApplication);
				return pParent && (*pParent)->m_Settings.m_ParentApplication == _pApplication->m_Name;
			}
		;

		// A forced stop detaches the guest before it attempts termination. Do not treat detachment as proof that the storage is unused.
		{
			TCVector<TCSharedPointer<CEnvironment>> ForceStoppingEnvironments;
			for (auto &pEnvironment : mp_pEnvironmentManager->m_Environments)
			{
				if (pEnvironment->m_bForceStopping && (fUsesStorage(*pEnvironment) || fsp_EnvironmentMountsDirectory(*pEnvironment, Directory)))
					ForceStoppingEnvironments.f_Insert(fg_TempCopy(pEnvironment));
			}

			for (auto &pEnvironment : ForceStoppingEnvironments)
			{
				if (pEnvironment->m_bForceStopping)
					co_await pEnvironment->m_OnForceStopFinished.f_Insert().f_Future();
			}
		}

		{
			TCVector<TCSharedPointer<CEnvironment>> ConfinedEnvironments;
			for (auto &pEnvironment : mp_pEnvironmentManager->m_Environments)
			{
				if (fUsesStorage(*pEnvironment))
					ConfinedEnvironments.f_Insert(fg_TempCopy(pEnvironment));

				if (fsp_EnvironmentMountsDirectory(*pEnvironment, Directory))
					pFileApplyClosure->f_AddEnvironment(pEnvironment);
			}

			for (auto &pEnvironment : ConfinedEnvironments)
				pFileApplyClosure->f_AddEnvironment(pEnvironment);

			// During shutdown, the environment stop skips the guest package and file-apply waits.
			for (auto &pEnvironment : ConfinedEnvironments)
			{
				if (pEnvironment->f_IsStarted() || pEnvironment->m_bStarting || pEnvironment->m_bStopping)
					co_await (mp_pEnvironmentManager->f_StopEnvironmentAfterAgentUpdates(pEnvironment, GuestDeferralsEnd) % "Failed to stop environment before closing encryption");
			}

			// Wait for blocking operations that still write by path because an unmount can redirect those writes to the mount point.
			for (auto &pEnvironment : ConfinedEnvironments)
			{
				while (pEnvironment->m_nHostStagings)
				{
					auto StagingsEnded = pEnvironment->m_OnHostStagingsEnded.f_Insert().f_Future();
					if (mp_Shutdown.f_IsShuttingDown())
					{
						co_await
							(
								fg_Move(StagingsEnded).f_Timeout(mp_Shutdown.f_GracefulTimeLeft(), "Timed out waiting for the staging of applications on the host")
								% "Not closing encryption while applications are staged into its storage"
							)
						;
					}
					else
						co_await fg_Move(StagingsEnded);
				}
			}
		}

		// Stop containers using encrypted bind mounts before unmounting their storage. An active mount in a surviving container can keep
		// the device busy.
		{
			TCVector<TCSharedPointer<CEnvironment>> MountingEnvironments;
			for (auto &pEnvironment : mp_pEnvironmentManager->m_Environments)
			{
				if (!pEnvironment->f_IsStarted() && !pEnvironment->m_bStarting && !pEnvironment->m_bStopping)
					continue;

				if (fsp_EnvironmentMountsDirectory(*pEnvironment, Directory))
				{
					pFileApplyClosure->f_AddEnvironment(pEnvironment);
					MountingEnvironments.f_Insert(fg_TempCopy(pEnvironment));
				}
			}

			for (auto &pEnvironment : MountingEnvironments)
				co_await (mp_pEnvironmentManager->f_StopEnvironmentAfterAgentUpdates(pEnvironment, GuestDeferralsEnd) % "Failed to stop environment before closing encryption");
		}

		co_return {};
	}

	auto CAppManagerActor::fp_GetEncryptionScriptEnvironment(CApplication const &_Application, EEncryptOperation _Operation, bool _bForceOverwrite) -> TCMap<CStr, CStr>
	{
		CStr UniqueName = CHash_SHA256::fs_DigestFromData(mp_State.m_RootDirectory.f_GetStr(), mp_State.m_RootDirectory.f_GetLen()).f_GetString().f_Left(8);

		CStr DeviceName;
		if (mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("UniqueEncriptionDeviceName", true).f_Boolean())
			DeviceName = "enc_{}_{}"_f << UniqueName << _Application.m_Name.f_LowerCase();
		else
			DeviceName = "enc_{}"_f << _Application.m_Name.f_LowerCase();

		CStr ZPoolName;
		if (mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("UniqueZPoolName", false).f_Boolean())
			ZPoolName = "zpool_{}_{}"_f << UniqueName << _Application.m_Name.f_LowerCase();
		else
			ZPoolName = "zpool_{}"_f << _Application.m_Name.f_LowerCase();

		TCMap<CStr, CStr> Environment;
		Environment["MibCloudApp_EncryptionStorage"] = _Application.m_Settings.m_EncryptionStorage;
		Environment["MibCloudApp_EncryptionFileSystem"] = _Application.m_Settings.m_EncryptionFileSystem;
		Environment["MibCloudApp_DeviceName"] = DeviceName;
		Environment["MibCloudApp_ZPoolName"] = ZPoolName;
		Environment["MibCloudApp_MountPoint"] = _Application.f_GetDirectory();
		if (_Operation == EEncryptOperation_Setup && _bForceOverwrite)
			Environment["MibCloudApp_ForceOverwrite"] = "1";

		return Environment;
	}
#endif

	// Encrypted storage can't be set up or opened under the name until the returned scope ends.
	COnScopeExitShared CAppManagerActor::fp_RegisterEncryptionClose(CStr const &_Name)
	{
		CStr DeviceOwner = _Name.f_LowerCase();
		++mp_EncryptionCloses[DeviceOwner][_Name];

		return g_OnScopeExitShared / [this, DeviceOwner, Name = _Name]
			{
				auto &Closes = mp_EncryptionCloses[DeviceOwner];
				if (!--Closes[Name])
					Closes.f_Remove(Name);
				if (Closes.f_IsEmpty())
					mp_EncryptionCloses.f_Remove(DeviceOwner);
			}
		;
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

		// The device is named after the application, so the close for a removed application would also close the storage of a new one.
		// A new application without encrypted storage would lose the files that it installs below the old mount.
		auto *pCloses = mp_EncryptionCloses.f_FindEqual(pEncryptionApplication->m_Name.f_LowerCase());
		bool bUsesClosingStorage = false;
		if (pCloses && !pEncryptionApplication->m_Settings.m_EncryptionStorage.f_IsEmpty())
			bUsesClosingStorage = true;
		else if (pCloses && _Operation == EEncryptOperation_Setup && !mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(*pEncryptionApplication))
			bUsesClosingStorage = pCloses->f_FindEqual(pEncryptionApplication->m_Name) != nullptr;

		if (_Operation != EEncryptOperation_Close && !pEncryptionApplication->m_bClosingEncryption && bUsesClosingStorage)
			co_return DMibErrorInstance("The encrypted storage of a removed application '{}' is still being closed. Try again later."_f << pEncryptionApplication->m_Name);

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

		COnScopeExitShared EndClose;
		if (_Operation == EEncryptOperation_Close)
			EndClose = fp_RegisterEncryptionClose(pEncryptionApplication->m_Name);

		CSymmetricKey Key;

		auto ClosingEncryption = g_OnScopeExit / [pEncryptionApplication]
			{
				pEncryptionApplication->m_bClosingEncryption = false;
			}
		;

		if (_Operation == EEncryptOperation_Close)
		{
			ClosingEncryption.f_Clear();
			pEncryptionApplication->m_bClosingEncryption = true;

			// Stops that wait for this one check whether they can go on
			{
				auto OnStops = fg_Move(pEncryptionApplication->m_OnStops);
				for (auto &OnStop : OnStops)
					OnStop.f_SetResult();
			}

			co_await fp_CloseEncryption_ReleaseStorage(pEncryptionApplication);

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

			// Check after the key arrives because the shutdown stop pass may already have skipped storage that was closed. A setup or open
			// script already running can finish and leave storage mounted.
			if (mp_State.m_bStoppingApp || mp_Shutdown.f_RefusesLaunches())
			{
				co_return DMibErrorInstance
					(
						"The AppManager is shutting down, so the encrypted storage of '{}' is not {}"_f
						<< pEncryptionApplication->m_Name
						<< (_Operation == EEncryptOperation_Setup ? "set up" : "opened")
					)
				;
			}

			// A forced removal can finish before an encryption script returns. Storage opened by that script may stay open until a later
			// add closes it.
			if (pEncryptionApplication->m_bDeleted || _pApplication->m_bDeleted || pEncryptionApplication->m_bForceRemoving || _pApplication->m_bForceRemoving)
				co_return DMibErrorInstance("The application '{}' of the encrypted storage has been deleted"_f << pEncryptionApplication->m_Name);
		}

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
					, fp_GetEncryptionScriptEnvironment(*pEncryptionApplication, _Operation, _bForceOverwrite)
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
			// A removal can close the storage while this waits for the monitor, and the flag then belongs to the close
			ClosingEncryption.f_Clear();
			pEncryptionApplication->m_bClosingEncryption = false;
			fp_AppEncryptionStateChanged(pEncryptionApplication, true);

			CHostMonitor::CMonitorPathOptions PathOptions;
			PathOptions.m_Path = pEncryptionApplication->f_GetDirectory();
			if (mp_pHostMonitor->f_Monitor())
			{
				auto Subscription = co_await mp_pHostMonitor->f_Monitor()(&CHostMonitor::f_MonitorPath, PathOptions);
				if (pEncryptionApplication->m_bEncryptionOpened)
					pEncryptionApplication->m_DirectoryMonitorSubscription = fg_Move(Subscription);
			}
		}
		else if (_Operation == EEncryptOperation_Close)
			fp_AppEncryptionStateChanged(pEncryptionApplication, false);

		co_return {};
#endif
	}
}
