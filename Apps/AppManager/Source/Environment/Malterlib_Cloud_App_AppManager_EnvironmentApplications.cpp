// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	void CAppManagerActor::CEnvironmentManager::f_OnEnvironmentApplicationStateChange
		(
			TCSharedPointer<CEnvironment> const &_pEnvironment
			, CAppManagerEnvironmentInterface::CApplicationStateChange const &_Change
		)
	{
		auto *pFindApplication = mp_pThis->mp_Applications.f_FindEqual(_Change.m_Application);
		if (!pFindApplication)
			return;

		auto pApplication = *pFindApplication;

		if (pApplication->m_pLaunchedEnvironment != _pEnvironment)
			return;

		// Wait for the application's own startup result before accepting non-error agent reports for a distributed application.
		if
		(
			_Change.m_StatusSeverity != CAppManagerInterface::EStatusSeverity_Error
			&& pApplication->m_Settings.m_bDistributedApp
			&& (!pApplication->m_bDistributedStartupFinished || !pApplication->m_AppInterface)
		)
		{
			return;
		}

		// Fail the waits for the registration and startup of the application
		if (_Change.m_StatusSeverity == CAppManagerInterface::EStatusSeverity_Error)
		{
			pApplication->m_bDistributedStartupFinished = false;
			mp_pThis->fp_AbortPendingDistributedAppWaits(*pApplication, _Change.m_Status);
			pApplication->m_bEnvironmentLaunchFailed = true;
		}

		// A stop in progress already set the status
		if (pApplication->m_bStopped && pApplication->m_bPendingStop)
			return;

		mp_pThis->fp_AppLaunchStateChanged(pApplication, _Change.m_Status, _Change.m_StatusSeverity);
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_ConfirmEnvironmentAppStart(TCSharedPointer<CApplication> _pApplication)
	{
		// Losing the connection alone leaves application status unchanged so dependents do not stop during a brief disconnect.
		if (_pApplication->m_bDistributedStartupFinished && _pApplication->m_LaunchStatusSeverity == CAppManagerInterface::EStatusSeverity_None)
		{
			// A backup that began during the disconnect waits for these
			auto OnStarted = fg_Move(_pApplication->m_OnStartedDistributedApp);
			for (auto &Promise : OnStarted)
				Promise.f_SetResult();

			co_return {};
		}

		umint AppInterfaceAssignSequence = _pApplication->m_AppInterfaceAssignSequence;

		_pApplication->m_bDistributedStartupFinished = false;
		mp_pThis->fp_AppLaunchStateChanged(_pApplication, "Launched (waiting for app to fully start)", CAppManagerInterface::EStatusSeverity_Warning);

		auto StartResult = co_await mp_pThis->fp_WaitForApplicationStartResult(_pApplication).f_Wrap();

		if (_pApplication->m_bDeleted || _pApplication->m_bLaunching || _pApplication->m_AppInterfaceAssignSequence != AppInterfaceAssignSequence)
			co_return {};

		// The agent can report the exit of the process before its successful startup result arrives over the other connection
		if (StartResult && _pApplication->m_LaunchStatusSeverity == CAppManagerInterface::EStatusSeverity_Error)
			co_return {};

		// Keep the stop or disconnect status if the application startup result arrives after a stop began or the environment association
		// ended.
		bool bStopped = _pApplication->m_bStopped || !_pApplication->m_pLaunchedEnvironment;

		_pApplication->m_bDistributedStartupFinished = true;

		if (!StartResult)
		{
			CStr Error = fg_AppManager_SanitizeGuestError(StartResult.f_GetExceptionStr(), 16 * 1024);
			if (bStopped)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "The startup of application '{}' ended after it stopped: {}", _pApplication->m_Name, Error);

				co_return {};
			}

			// A late report of the agent about the launch must not replace the error
			_pApplication->m_bDistributedStartupFinished = false;
			mp_pThis->fp_AppLaunchStateChanged(_pApplication, "Launched (app startup failed: '{}')"_f << Error, CAppManagerInterface::EStatusSeverity_Error);

			co_return {};
		}

		auto OnStarted = fg_Move(_pApplication->m_OnStartedDistributedApp);
		for (auto &Promise : OnStarted)
			Promise.f_SetResult();

		if (!bStopped)
			mp_pThis->fp_AppLaunchStateChanged(_pApplication, "Launched", CAppManagerInterface::EStatusSeverity_None);

		co_return {};
	}
}
