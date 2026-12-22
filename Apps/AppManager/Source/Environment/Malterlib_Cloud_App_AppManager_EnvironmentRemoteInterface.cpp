// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentAdd(CStr _Name, CEnvironmentSettings _Settings)
	{
		NAppManager::CEnvironmentSettings EnvironmentSettings;
		EEnvironmentSetting ChangedSettings = EEnvironmentSetting_None;
		EnvironmentSettings.f_FromInterfaceSettings(_Settings, ChangedSettings);

		co_return co_await m_pThis->mp_pEnvironmentManager->f_AddEnvironment
			(
				_Name
				, EnvironmentSettings
				, ChangedSettings
				, [](CStr const &_Info)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment Add: {}", _Info);
				}
				, fg_GetCallingHostInfo()
			)
		;
	}

	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentRemove(CStr _Name)
	{
		co_return co_await m_pThis->mp_pEnvironmentManager->f_RemoveEnvironment
			(
				_Name
				, false
				, [](CStr const &_Info)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment Remove: {}", _Info);
				}
				, fg_GetCallingHostInfo()
			)
		;
	}

	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentChangeSettings(CStr _Name, CEnvironmentSettings _Settings)
	{
		NAppManager::CEnvironmentSettings EnvironmentSettings;
		EEnvironmentSetting ChangedSettings = EEnvironmentSetting_None;
		EnvironmentSettings.f_FromInterfaceSettings(_Settings, ChangedSettings);

		co_return co_await m_pThis->mp_pEnvironmentManager->f_ChangeEnvironmentSettings
			(
				_Name
				, EnvironmentSettings
				, ChangedSettings
				, [](CStr const &_Info)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment Change Settings: {}", _Info);
				}
				, fg_GetCallingHostInfo()
			)
		;
	}

	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentStart(CStr _Name)
	{
		co_return co_await m_pThis->mp_pEnvironmentManager->f_StartEnvironment(_Name, fg_GetCallingHostInfo());
	}

	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentPull(CStr _Name)
	{
		co_return co_await m_pThis->mp_pEnvironmentManager->f_PullEnvironment(_Name, fg_GetCallingHostInfo());
	}

	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentStop(CStr _Name)
	{
		co_return co_await m_pThis->mp_pEnvironmentManager->f_StopEnvironment(_Name, fg_GetCallingHostInfo());
	}

	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentRestart(CStr _Name)
	{
		co_return co_await m_pThis->mp_pEnvironmentManager->f_RestartEnvironment(_Name, fg_GetCallingHostInfo());
	}

	auto CAppManagerActor::CAppManagerInterfaceImplementation::f_GetEnvironments() -> TCFuture<TCMap<CStr, CEnvironmentInfo>>
	{
		auto pThis = m_pThis;
		auto Auditor = pThis->f_Auditor();

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["//Command//"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentEnum"}};

		// Keep environment permission keys separate from application keys because the names can coincide.
		for (auto &pEnvironment : pThis->mp_pEnvironmentManager->m_Environments)
		{
			auto &Environment = *pEnvironment;

			Permissions[CStr("Environment//{}"_f << Environment.m_Name)] =
				{
					CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", Environment.m_Name)}
					.f_Description("Access environment {} in AppManager"_f << Environment.m_Name)
				}
			;
		}

		TCSet<CStr> ApplicationNames;
		for (auto &pApplication : pThis->mp_Applications)
			ApplicationNames[pApplication->m_Name];

		for (auto &pEnvironment : pThis->mp_pEnvironmentManager->m_Environments)
		{
			for (auto *pName : {&pEnvironment->m_Settings.m_AgentApplication, &pEnvironment->m_Settings.m_ParentApplication})
			{
				if (!pName->f_IsEmpty())
					ApplicationNames[*pName];
			}
		}

		for (auto &ApplicationName : ApplicationNames)
		{
			Permissions[CStr("Application//{}"_f << ApplicationName)] =
				{
					CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", ApplicationName)}.f_Description("Access application {} in AppManager"_f << ApplicationName)
				}
			;
		}

		auto HasPermissions = co_await (pThis->mp_Permissions.f_HasPermissions("Enumerate environments in AppManager", Permissions) % "Permission denied enumerating environments" % Auditor);

		if (!HasPermissions["//Command//"])
			co_return Auditor.f_AccessDenied("(Environment enum)", Permissions["//Command//"]);

		auto fHasApplicationPermission = [&](CStr const &_Application)
			{
				auto pHasPermission = HasPermissions.f_FindEqual(CStr("Application//{}"_f << _Application));
				return pHasPermission && *pHasPermission;
			}
		;

		// Access to applications that were added during the check, or are being added, is unknown, so hide them too
		for (auto *pApplications : {&pThis->mp_Applications, &pThis->mp_AddingApplications})
		{
			for (auto &pApplication : *pApplications)
				ApplicationNames[pApplication->m_Name];
		}

		TCMap<CStr, CEnvironmentInfo> OutputEnvironments;
		for (auto &pEnvironment : pThis->mp_pEnvironmentManager->m_Environments)
		{
			auto &Environment = *pEnvironment;

			auto pHasPermission = HasPermissions.f_FindEqual(CStr("Environment//{}"_f << Environment.m_Name));
			if (!pHasPermission || !*pHasPermission)
				continue;

			auto &OutputEnvironment = OutputEnvironments[Environment.m_Name] = pThis->mp_pEnvironmentManager->f_GetEnvironmentInfo(Environment);

			for (auto &ApplicationName : ApplicationNames)
			{
				if (fHasApplicationPermission(ApplicationName))
					continue;

				if (OutputEnvironment.m_Status.f_Find(ApplicationName) >= 0)
					OutputEnvironment.m_Status = "The status names an application that you do not have access to";
			}

			if (!fHasApplicationPermission(OutputEnvironment.m_AgentApplication))
				OutputEnvironment.m_AgentApplication.f_Clear();
			if (!fHasApplicationPermission(OutputEnvironment.m_ParentApplication))
				OutputEnvironment.m_ParentApplication.f_Clear();

			for (auto iApplication = OutputEnvironment.m_Applications.f_GetIterator(); iApplication;)
			{
				if (fHasApplicationPermission(*iApplication))
					++iApplication;
				else
					iApplication.f_Remove();
			}
		}

		Auditor.f_Info("Enum environments");
		co_return fg_Move(OutputEnvironments);
	}
}
