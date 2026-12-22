// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	// Reserve removal in the same actor turn as this check.
	CStr CAppManagerActor::CEnvironmentManager::fp_CheckEnvironmentRemoval(CEnvironment const &_Environment)
	{
		for (auto &pApplication : mp_pThis->mp_Applications)
		{
			if (pApplication->m_Settings.m_LaunchEnvironment == _Environment.m_Name)
				return fg_Format("Environment '{}' is used by application '{}'. Change the application settings first.", _Environment.m_Name, pApplication->m_Name);
		}

		if (_Environment.m_bRemoving)
			return fg_Format("Environment '{}' is already being removed", _Environment.m_Name);

		if (_Environment.m_nPendingInstalls)
			return fg_Format("Applications are being installed in environment '{}'", _Environment.m_Name);

		return {};
	}

	// Removal keeps the storage. Adding an environment with the same name reuses retained storage.
	auto CAppManagerActor::CEnvironmentManager::f_RemoveEnvironment(CStr _Name, TCFunction<void (CStr const &_Info)> _fOnInfo, CCallingHostInfo _CallingHostInfo) -> TCFuture<void>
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

		auto pEnvironment = *pFindEnvironment;

		if (CStr Error = fp_CheckEnvironmentRemoval(*pEnvironment); !Error.f_IsEmpty())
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

		// Cancel the instance's pending startup before waiting for idle. Otherwise startup can continue while removal waits.
		if (pEnvironment->m_bStarting)
			pEnvironment->f_AbortInstanceStart();

		// Even an environment with no applications may be installing OS packages. Stopping then can leave the host packages broken.
		auto UpdateAdmissionClosed = co_await (fp_CloseUpdateAdmissionWhenIdle(pEnvironment) % "Failed to wait for the environment operations" % Auditor);

		co_await (fp_StopEnvironmentInternal(pEnvironment) % "Failed to stop environment" % Auditor);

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

		if (auto *pEnvironmentsState = mp_pThis->mp_State.m_StateDatabase.m_Data.f_GetMember("Environments"))
		{
			if (pEnvironmentsState->f_GetMember(_Name))
				pEnvironmentsState->f_RemoveMember(_Name);
		}

		co_await (mp_pThis->mp_State.m_StateDatabase.f_Save() % "Failed to save state" % Auditor);

		fp_UnregisterEnvironmentPermissions(pEnvironment) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to unregister environment permissions");

		_fOnInfo(fg_Format("Environment '{}' was successfully removed", _Name));
		Auditor.f_Info(fg_Format("Removed environment '{}'", _Name));

		co_return {};
	}
}
