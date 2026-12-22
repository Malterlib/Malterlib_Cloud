// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

#include <Mib/Concurrency/LogError>

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::CEnvironmentManager::f_AddEnvironment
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

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentAdd"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;
		_Settings.f_AddPermissionQueries(Permissions, _ChangedSettings, _Settings.m_Type);

		// Enabling automatic start can start the environment during dependency processing, so an add with that setting requires start
		// permission.
		bool bAutoStart = (_ChangedSettings & EEnvironmentSetting_AutoStart) ? _Settings.m_bAutoStart : CEnvironmentSettings().m_bAutoStart;
		if (bAutoStart)
			Permissions["Start"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentStart"}};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_pThis->mp_Permissions.f_HasPermissions("Add environment in AppManager", Permissions, _CallingHostInfo) % "Permission denied adding environment" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment add, command)", Permissions["Command"]);

		if (bAutoStart && !HasPermissions["Start"])
			co_return Auditor.f_AccessDenied("(Environment add, automatic start)", Permissions["Start"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment add, environment name)", Permissions["Environment"]);

		for (auto *pName : {"HostAccess", "AgentApplication", "ParentApplication"})
		{
			if (auto *pHasPermission = HasPermissions.f_FindEqual(pName); pHasPermission && !*pHasPermission)
				co_return Auditor.f_AccessDenied("(Environment add, {})"_f << pName, Permissions[pName]);
		}

		// Windows ignores a period at the end of a directory name
		if (!CVersionManager::fs_IsValidApplicationName(_Name) || _Name.f_EndsWith("."))
			co_return Auditor.f_Exception(fg_Format("'{}' is not a valid environment name", _Name));

		// File names are made of the name and a suffix
		constexpr umint c_MaxNameLength = 200;
		if (_Name.f_GetLen() > c_MaxNameLength)
			co_return Auditor.f_Exception(fg_Format("The environment name '{}' is longer than {} characters", _Name, c_MaxNameLength));

		CEnvironmentSettings NewSettings;
		NewSettings.f_ApplySettings(_ChangedSettings, _Settings);

		co_await (f_CheckApplicationDirectoryOwners(NewSettings.m_ParentApplication) % Auditor);

		// Check access to already running and starting Colima environments before adding shares that can require their restart.
		if (CContainerRuntime::fs_UsesColimaSystem(NewSettings))
		{
			auto CheckedNames = f_RunningColimaEnvironmentNames(_Name);

			co_await f_CheckEnvironmentRestartAccess(CheckedNames, "Restart environments to share the directories of a colima environment in AppManager", _CallingHostInfo);

			for (auto &RunningName : f_RunningColimaEnvironmentNames(_Name))
			{
				if (CheckedNames.f_Contains(RunningName) < 0)
				{
					Auditor.f_Error(fg_Format("Colima environment '{}' is now running or starting and needs a restart access check", RunningName));
					co_return DMibErrorInstance("An additional Colima environment needs a restart access check. Add the environment again.");
				}
			}
		}

		if (m_Environments.f_FindEqual(_Name))
			co_return Auditor.f_Exception(fg_Format("Environment '{}' already exists", _Name));

		// Reject names that differ only by case because the storage path may be case-insensitive.
		for (auto &pEnvironment : m_Environments)
		{
			if (pEnvironment->m_Name.f_CmpNoCase(_Name) == 0)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' differs from environment '{}' only in case", _Name, pEnvironment->m_Name));
		}

		// Hold the name through removal because the listen and permission entries use that name.
		for (auto &RemovingName : mp_RemovingEnvironmentNames)
		{
			if (RemovingName.f_CmpNoCase(_Name) == 0)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' is still being removed", RemovingName));
		}

		if (NewSettings.m_AgentApplication.f_IsEmpty() && NewSettings.f_Traits().m_bRunsInGuest)
			NewSettings.m_AgentApplication = "SelfUpdate.{}"_f << NewSettings.f_Traits().m_GuestPlatform;

		{
			CStr Error;
			if (!NewSettings.f_Validate(Error))
				co_return Auditor.f_Exception(Error);
		}

		if (CStr Error = fp_CheckNewParentApplication(NewSettings.m_ParentApplication); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		if (CStr Error = fp_CheckEnvironmentAccounts(NewSettings); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		if (CStr Sharing = fp_FindEnvironmentSharingVMImage(_Name, NewSettings); !Sharing.f_IsEmpty())
			co_return Auditor.f_Exception(fg_Format("VM image '{}' is used by environment '{}'", NewSettings.m_VMImage, Sharing));

		auto pEnvironment = m_Environments[_Name] = fg_Construct(_Name, mp_pThis);
		pEnvironment->m_Settings = NewSettings;

		// Nothing can start the environment until it is saved
		pEnvironment->m_bRemoving = true;
		auto RollBack = g_OnScopeExit / [this, pEnvironment, _Name]
			{
				pEnvironment->m_bDeleted = true;

				if (auto *pCurrent = m_Environments.f_FindEqual(_Name); pCurrent && *pCurrent == pEnvironment)
					m_Environments.f_Remove(_Name);

				if (auto *pEnvironmentsState = mp_pThis->mp_State.m_StateDatabase.m_Data.f_GetMember("Environments"); pEnvironmentsState && pEnvironmentsState->f_GetMember(_Name))
					pEnvironmentsState->f_RemoveMember(_Name);

				// Another save can have stored the environment meanwhile
				mp_pThis->mp_State.m_StateDatabase.f_Save() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to save the restored environment state");

				fp_UnregisterEnvironmentPermissions(pEnvironment) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to unregister environment permissions");
			}
		;

		co_await (fp_RegisterEnvironmentPermissions(pEnvironment) % "Failed to register environment permissions" % Auditor);

		_fOnInfo("Saving environment state");
		co_await (fp_UpdateEnvironmentJson(pEnvironment) % "Failed to save environment state" % Auditor);

		RollBack.f_Clear();
		pEnvironment->m_bRemoving = false;

		// The status sensor can still show that an earlier environment with this name was removed
		pEnvironment->f_SetStatus(fg_TempCopy(pEnvironment->m_Status), pEnvironment->m_StatusSeverity);

		if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
			mp_pThis->fp_UpdateApplicationDependencies();

		_fOnInfo(fg_Format("Environment '{}' was successfully added", _Name));
		Auditor.f_Info(fg_Format("Added environment '{}'", _Name));

		co_return {};
	}
}
