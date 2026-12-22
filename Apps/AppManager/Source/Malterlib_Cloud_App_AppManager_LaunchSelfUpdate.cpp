// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::fp_LaunchSelfUpdateSource(TCSharedPointer<CApplication> _pApplication) -> TCFuture<CAppLaunchResult>
	{
		CAppLaunchResult Result;

		if (!_pApplication->m_bJustUpdated)
		{
			fp_AppLaunchStateChanged(_pApplication, "Ready", CAppManagerInterface::EStatusSeverity_None);
			_pApplication->m_bLaunched = true;

			co_return fg_Move(Result);
		}

		_pApplication->m_bJustUpdated = false;

		fp_AppLaunchStateChanged(_pApplication, "Self update source - running self update", CAppManagerInterface::EStatusSeverity_Warning);
		Result.m_bQuitManager = co_await fp_SelfUpdate(_pApplication);
		if (Result.m_bQuitManager)
			fp_AppLaunchStateChanged(_pApplication, "Self update source - restarting self", CAppManagerInterface::EStatusSeverity_Warning);
		else
			fp_AppLaunchStateChanged(_pApplication, "Ready", CAppManagerInterface::EStatusSeverity_None);

		_pApplication->m_bLaunched = true;

		co_return fg_Move(Result);
	}
}
