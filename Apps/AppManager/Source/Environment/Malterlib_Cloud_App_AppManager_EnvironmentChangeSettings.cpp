// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	// Authorize the requested change. The caller must recheck the environment and settings after the permission lookup can suspend.
	auto CAppManagerActor::CEnvironmentManager::fp_CheckSettingsChangeAccess
		(
			CStr _Name
			, CEnvironmentSettings _Settings
			, EEnvironmentSetting _ChangedSettings
			, CCallingHostInfo _CallingHostInfo
			, CDistributedAppAuditor _Auditor
		)
		-> TCFuture<CSettingsChangeAccess>
	{
		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentChangeSettings"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;

		CSettingsChangeAccess Access;
		Access.m_QueriedType = _Settings.m_Type;
		bool bQueriedAutoStart = false;
		if (auto *pFindEnvironment = m_Environments.f_FindEqual(_Name))
		{
			Access.m_QueriedType = (*pFindEnvironment)->m_Settings.m_Type;
			bQueriedAutoStart = (*pFindEnvironment)->m_Settings.m_bAutoStart;
		}

		_Settings.f_AddPermissionQueries(Permissions, _ChangedSettings, Access.m_QueriedType);

		Access.m_bRequestsAutoStart = (_ChangedSettings & EEnvironmentSetting_AutoStart) && _Settings.m_bAutoStart;
		Access.m_bEnablesAutoStart = Access.m_bRequestsAutoStart && !bQueriedAutoStart;
		if (Access.m_bEnablesAutoStart)
			Permissions["Start"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentStart"}};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_pThis->mp_Permissions.f_HasPermissions("Change environment settings in AppManager", Permissions, _CallingHostInfo)
				% "Permission denied changing environment settings"
				% _Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return _Auditor.f_AccessDenied("(Environment change settings, command)", Permissions["Command"]);

		if (Access.m_bEnablesAutoStart && !HasPermissions["Start"])
			co_return _Auditor.f_AccessDenied("(Environment change settings, automatic start)", Permissions["Start"]);

		if (!HasPermissions["Environment"])
			co_return _Auditor.f_AccessDenied("(Environment change settings, environment name)", Permissions["Environment"]);

		for (auto *pName : {"HostAccess", "AgentApplication", "ParentApplication"})
		{
			if (auto *pHasPermission = HasPermissions.f_FindEqual(pName); pHasPermission && !*pHasPermission)
				co_return _Auditor.f_AccessDenied("(Environment change settings, {})"_f << pName, Permissions[pName]);
		}

		co_return Access;
	}

	CStr CAppManagerActor::CEnvironmentManager::fp_CheckParentApplicationChange(CEnvironment const &_Environment)
	{
		// Require the current storage to be open so the parent change can check whether its directory exists.
		CStr StorageError;
		CAppManagerInterface::EStatusSeverity StorageSeverity;
		if (!f_EnvironmentStorageReady(_Environment, StorageError, StorageSeverity))
			return "The parent application cannot change while the environment storage is unavailable: {}"_f << StorageError;

		// Check for host staging work before changing the parent. Its files still resolve through the current parent's storage.
		if (_Environment.m_nPendingInstalls || _Environment.m_nHostStagings)
			return fg_Format("Applications are being installed in environment '{}'", _Environment.m_Name);

		for (auto &pAdding : mp_pThis->mp_AddingApplicationsInStorage)
		{
			if (pAdding->m_Settings.m_LaunchEnvironment == _Environment.m_Name)
				return fg_Format("Application '{}' is being added to environment '{}'", pAdding->m_Name, _Environment.m_Name);
		}

		if (_Environment.f_IsStarted() || _Environment.m_bStarting)
			return "Stop the environment before changing the parent application, because it moves the environment storage";

		return {};
	}

	CStr CAppManagerActor::CEnvironmentManager::fp_CheckNewParentApplication(CStr const &_ParentApplication)
	{
		if (!_ParentApplication.f_IsEmpty() && !mp_pThis->mp_Applications.f_FindEqual(_ParentApplication))
			return fg_Format("Parent application '{}' does not exist", _ParentApplication);

		if (auto *pParent = mp_pThis->mp_Applications.f_FindEqual(_ParentApplication); pParent && f_ApplicationRemoteStorageEnvironment(**pParent))
			return fg_Format("Parent application '{}' keeps its files in environment-managed storage", _ParentApplication);
		else if (pParent && (*pParent)->f_IsChildApp() && !(*pParent)->m_pParentApplication)
			return fg_Format("The parent of application '{}' does not exist", _ParentApplication);

		return {};
	}

	EEnvironmentSetting CAppManagerActor::CEnvironmentManager::fsp_VMBundleSettings(CEnvironmentSettings const &_Settings)
	{
		// Treat a parent change as a possible bundle change, even if the image name stays the same.
		if (_Settings.f_Traits().m_bHasMachineBundle)
			return EEnvironmentSetting_VMImage | EEnvironmentSetting_ParentApplication;

		return EEnvironmentSetting_VMImage;
	}

	auto CAppManagerActor::CEnvironmentManager::fp_CheckSettingsChangeState(CEnvironment const &_Environment, CEnvironmentSettings const &_NewSettings, EEnvironmentSetting _ChangedSettings)
		-> CStr
	{
		// The deletion would continue in the storage of the new parent or runtime, which can hold the data of an earlier environment with this name
		if ((_ChangedSettings & (EEnvironmentSetting_ParentApplication | EEnvironmentSetting_ContainerRuntime)) && _Environment.m_bDataRemovalStarted)
			return fg_Format("The data of environment '{}' is being deleted. Remove the environment with --delete-application-data to finish that.", _Environment.m_Name);

		if ((_ChangedSettings & (EEnvironmentSetting_VMImage | EEnvironmentSetting_ParentApplication)))
		{
			if (CStr Sharing = fp_FindEnvironmentSharingVMImage(_Environment.m_Name, _NewSettings); !Sharing.f_IsEmpty())
				return fg_Format("VM image '{}' is used by environment '{}'", _NewSettings.m_VMImage, Sharing);
		}

		// Refuse a bundle change while the environment still uses its current image. The sharing check follows its configured image.
		if
		(
			(_ChangedSettings & fsp_VMBundleSettings(_NewSettings))
			&& (_Environment.f_IsStarted() || _Environment.m_bStarting || _Environment.m_bStopping || _Environment.m_bWindowOpen || _Environment.m_Actor)
		)
		{
			return "Stop the environment before changing its VM image or parent application";
		}

		if (_ChangedSettings & EEnvironmentSetting_Type)
			return "Remove and add the environment to change its type";

		// The start can already have taken the earlier mounts, which the checks that protect encrypted storage would no longer see
		if ((_ChangedSettings & EEnvironmentSetting_ContainerExtraMounts) && _Environment.m_bStarting)
			return "Wait until the environment has started, or stop it, before changing its mounts";

		// A stopped container can still exist in its original runtime. Keep that runtime until the container has been removed.
		if ((_ChangedSettings & EEnvironmentSetting_ContainerRuntime) && !_Environment.m_InstanceState.m_ContainerFingerprint.f_IsEmpty())
			return "The container of the environment exists. Remove and add the environment to change its container runtime.";

		// Keep the runtime fixed while the environment is starting, running or stopping so teardown reaches the correct instance.
		if ((_ChangedSettings & EEnvironmentSetting_ContainerRuntime) && (_Environment.f_IsStarted() || _Environment.m_bStarting || _Environment.m_bStopping))
			return "Stop the environment before changing the container runtime";

		// Keep the same runtime through replacement because the pull and removal must use the same container store.
		if ((_ChangedSettings & EEnvironmentSetting_ContainerRuntime) && _Environment.m_bReplacingContainerAfterPull)
			return "The container of the environment is being replaced after a pull. Remove and add the environment to change its container runtime.";

		if ((_ChangedSettings & EEnvironmentSetting_ContainerRuntime) && fp_EnvironmentUsesRemoteStorage(_Environment))
		{
			for (auto &pApplication : mp_pThis->mp_Applications)
			{
				if (pApplication->m_Settings.m_LaunchEnvironment == _Environment.m_Name)
					return fg_Format("Application '{}' keeps its files in the storage of the container runtime. Remove the application first.", pApplication->m_Name);
			}
		}

		return {};
	}

	auto CAppManagerActor::CEnvironmentManager::f_ChangeEnvironmentSettings
		(
			CStr _Name
			, CEnvironmentSettings _Settings
			, EEnvironmentSetting _ChangedSettings
			, TCFunction<void (CStr const &_Info)> _fOnInfo
			, CCallingHostInfo _CallingHostInfo
		)
		-> TCFuture<void>
	{
		auto Auditor = mp_pThis->f_Auditor({}, _CallingHostInfo);

		CSettingsChangeAccess Access = co_await fp_CheckSettingsChangeAccess(_Name, _Settings, _ChangedSettings, _CallingHostInfo, Auditor);

		auto *pFindEnvironment = m_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			co_return Auditor.f_Exception(fg_Format("No such environment '{}'", _Name));

		auto pEnvironment = *pFindEnvironment;

		if (pEnvironment->m_bRemoving)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' is being added or removed", _Name));

		if (pEnvironment->m_Settings.m_Type != Access.m_QueriedType)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was replaced while its settings changed", _Name));

		// Recheck whether the change would enable automatic start because permissions may have been checked before another command disabled
		// it.
		if (Access.m_bRequestsAutoStart && !Access.m_bEnablesAutoStart && !pEnvironment->m_Settings.m_bAutoStart)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' changed during the permission check. Retry the settings change.", _Name));

		auto OldSettings = pEnvironment->m_Settings;
		auto NewSettings = OldSettings;
		NewSettings.f_ApplySettings(_ChangedSettings, _Settings);

		if (NewSettings.m_AgentApplication.f_IsEmpty() && NewSettings.f_Traits().m_bRunsInGuest)
			NewSettings.m_AgentApplication = "SelfUpdate.{}"_f << NewSettings.f_Traits().m_GuestPlatform;

		{
			CStr Error;
			if (!NewSettings.f_Validate(Error))
				co_return Auditor.f_Exception(Error);
		}

		EEnvironmentSetting ChangedSettings = pEnvironment->m_Settings.f_ChangedSettings(NewSettings);

		if (ChangedSettings == EEnvironmentSetting_None)
		{
			// An earlier change can have failed to save
			co_await (fp_UpdateEnvironmentJson(pEnvironment) % "Failed to save environment state" % Auditor);

			if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
				mp_pThis->fp_UpdateApplicationDependencies();

			_fOnInfo("No settings were changed");
			co_return {};
		}

		// Check restart access for changes to mounts, parent storage or runtime because they can change the Colima VM's shared directories.
		EEnvironmentSetting ColimaShareSettings = EEnvironmentSetting_ContainerExtraMounts | EEnvironmentSetting_ParentApplication | EEnvironmentSetting_ContainerRuntime;
		bool bColimaShareChange = (ChangedSettings & ColimaShareSettings) && (CContainerRuntime::fs_UsesColimaSystem(OldSettings) || CContainerRuntime::fs_UsesColimaSystem(NewSettings));
		TCVector<CStr> CheckedColimaNames;
		if (bColimaShareChange)
		{
			CheckedColimaNames = f_RunningColimaEnvironmentNames(_Name);
			co_await f_CheckEnvironmentRestartAccess(CheckedColimaNames, "Restart environments to change the colima shares in AppManager", _CallingHostInfo);

			if (pEnvironment->m_bDeleted || pEnvironment->m_bRemoving || pEnvironment->m_Settings.f_ChangedSettings(OldSettings) != EEnvironmentSetting_None)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was changed or removed while its settings changed", _Name));
		}

		if ((ChangedSettings & EEnvironmentSetting_ContainerRuntime) && !(pEnvironment->f_IsStarted() || pEnvironment->m_bStarting || pEnvironment->m_bStopping))
		{
			bool bDataVolumeExists = co_await (fp_EnvironmentDataVolumeExists(pEnvironment) % "Failed to check the data volume of the current container runtime" % Auditor);

			if (pEnvironment->m_bDeleted || pEnvironment->m_bRemoving || pEnvironment->m_Settings.f_ChangedSettings(OldSettings) != EEnvironmentSetting_None)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was changed or removed while its container runtime changed", _Name));

			if (bDataVolumeExists)
			{
				co_return Auditor.f_Exception
					(
						fg_Format
						(
							"The data volume of environment '{}' exists in the current container runtime, and another one can't use it. Remove and add the environment to change its "
							"container runtime. The current one keeps the data unless the environment is removed with --delete-application-data."
							, _Name
						)
					)
				;
			}
		}

		if (ChangedSettings & EEnvironmentSetting_ParentApplication)
		{
			if (CStr Error = fp_CheckParentApplicationChange(*pEnvironment); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			co_await (f_CheckApplicationDirectoryOwners(NewSettings.m_ParentApplication) % Auditor);

			// Changing the parent does not move retained storage. Reject a change that would strand it.
			CStr StorageDirectory = f_GetEnvironmentStorageDirectory(*pEnvironment);
			bool bHasStorage;
			{
				auto BlockingActorCheckout = fg_BlockingActor();

				bHasStorage = co_await
					(
						g_Dispatch(BlockingActorCheckout) / [StorageDirectory]()
						{
							return CFile::fs_FileExists(StorageDirectory, EFileAttrib_Directory);
						}
					)
				;
			}

			if (pEnvironment->m_bDeleted || pEnvironment->m_bRemoving || pEnvironment->m_Settings.f_ChangedSettings(OldSettings) != EEnvironmentSetting_None)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was changed or removed while its parent application changed", _Name));

			if (bHasStorage)
				co_return Auditor.f_Exception(fg_Format("The environment storage at '{}' exists. Remove and add the environment to change its parent application.", StorageDirectory));

			if (CStr Error = fp_CheckParentApplicationChange(*pEnvironment); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			if (CStr Error = fp_CheckNewParentApplication(NewSettings.m_ParentApplication); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);
		}

		if (ChangedSettings & (EEnvironmentSetting_ParentApplication | EEnvironmentSetting_AgentApplication))
		{
			if (CStr Error = fp_CheckEnvironmentAccounts(NewSettings); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);
		}

		if (CStr Error = fp_CheckSettingsChangeState(*pEnvironment, NewSettings, ChangedSettings); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		// Recheck the running and starting environments after the storage checks. An additional environment requires a new access check.
		if (bColimaShareChange)
		{
			for (auto &RunningName : f_RunningColimaEnvironmentNames(_Name))
			{
				if (CheckedColimaNames.f_Contains(RunningName) < 0)
				{
					Auditor.f_Error(fg_Format("Colima environment '{}' is now running or starting and needs a restart access check", RunningName));
					co_return DMibErrorInstance("An additional Colima environment needs a restart access check. Change the settings again.");
				}
			}
		}

		pEnvironment->m_Settings = NewSettings;

		if (ChangedSettings & EEnvironmentSetting_ContainerExtraMounts)
			mp_pThis->mp_bPendingAutoUpdate = true;

		// Clear the saved launch ID and agent fingerprint when changing bundles so setup cannot reuse the previous bundle’s recorded agent identity.
		if (ChangedSettings & fsp_VMBundleSettings(NewSettings))
		{
			pEnvironment->m_LaunchID = {};
			pEnvironment->m_InstanceState.m_VMAgentLaunchID = {};
			pEnvironment->m_InstanceState.m_VMAgentFingerprint = {};
		}

		// Queue configuration before saving so host-dispatched launches and update scripts can wait for the required packages. Keep the
		// request even if persistence fails because the new settings are already in memory.
		if ((ChangedSettings & EEnvironmentSetting_OSDependencies) && pEnvironment->f_IsStarted())
		{
			_fOnInfo("Configuring the running environment agent with the changed OS dependencies");
			fp_SendEnvironmentAgentConfig(*pEnvironment);
		}

		_fOnInfo("Saving environment state");
		auto SaveResult = co_await fp_UpdateEnvironmentJson(pEnvironment).f_Wrap();

		if (!SaveResult)
			co_return Auditor.f_Exception(fg_Format("Failed to save environment state: {}", SaveResult.f_GetExceptionStr()));

		_fOnInfo("Environment settings were successfully changed");
		if (ChangedSettings & EEnvironmentSetting_VMDataDiskGB)
			_fOnInfo("The data disk size only applies to a data disk that doesn't exist yet");

		Auditor.f_Info(fg_Format("Updated settings for environment '{}'", _Name));

		if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
			mp_pThis->fp_UpdateApplicationDependencies();

		co_return {};
	}
}
