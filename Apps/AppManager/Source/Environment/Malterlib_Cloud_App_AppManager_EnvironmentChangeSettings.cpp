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
		bool bQueriedAutoStart = false;
		if (auto *pFindEnvironment = m_Environments.f_FindEqual(_Name))
			bQueriedAutoStart = (*pFindEnvironment)->m_Settings.m_bAutoStart;

		_Settings.f_AddPermissionQueries(Permissions, _ChangedSettings);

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

		if (_Environment.m_nPendingInstalls)
			return fg_Format("Applications are being installed in environment '{}'", _Environment.m_Name);

		if (_Environment.f_IsStarted() || _Environment.m_bStarting)
			return "Stop the environment before changing the parent application, because it moves the environment storage";

		return {};
	}

	CStr CAppManagerActor::CEnvironmentManager::fp_CheckNewParentApplication(CStr const &_ParentApplication)
	{
		if (!_ParentApplication.f_IsEmpty() && !mp_pThis->mp_Applications.f_FindEqual(_ParentApplication))
			return fg_Format("Parent application '{}' does not exist", _ParentApplication);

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

		// Recheck whether the change would enable automatic start because permissions may have been checked before another command disabled
		// it.
		if (Access.m_bRequestsAutoStart && !Access.m_bEnablesAutoStart && !pEnvironment->m_Settings.m_bAutoStart)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' changed during the permission check. Retry the settings change.", _Name));

		auto OldSettings = pEnvironment->m_Settings;
		auto NewSettings = OldSettings;
		NewSettings.f_ApplySettings(_ChangedSettings, _Settings);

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

		if (ChangedSettings & (EEnvironmentSetting_ParentApplication | EEnvironmentSetting_AgentApplication))
		{
			if (CStr Error = fp_CheckEnvironmentAccounts(NewSettings); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);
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

		pEnvironment->m_Settings = NewSettings;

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
		Auditor.f_Info(fg_Format("Updated settings for environment '{}'", _Name));

		if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
			mp_pThis->fp_UpdateApplicationDependencies();

		co_return {};
	}
}
