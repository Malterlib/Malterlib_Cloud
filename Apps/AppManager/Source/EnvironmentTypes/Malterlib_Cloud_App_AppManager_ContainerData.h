// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "Malterlib_Cloud_App_AppManager_Container.h"

namespace NMib::NCloud::NAppManager
{
	struct CContainerDataOptions
	{
		CStr f_MountSource() const;

		CContainerRuntime m_Runtime;
		CStr m_EnvironmentName;
		CStr m_CleanupContainerName;
		CStr m_Owner; /// The label of the cleanup container
		CStr m_Image;
		CStr m_DataDirectory;
		TCActor<CContainerActor> m_Container;
		TCActor<CProcessLauncherActor> m_Launcher;
	};

	struct CContainerDataActor : public CActor
	{
		CContainerDataActor(CContainerDataOptions &&_Options);

		TCFuture<void> f_Prepare();
		TCFuture<bool> f_PrepareDelete();
		TCFuture<void> f_Delete();

	private:
		using CLaunchResult = CProcessLaunchActor::CSimpleLaunchResult;

		static void fsp_PrepareHostDirectory(CStr const &_DataDirectory);

		TCFuture<CLaunchResult> fp_RunCommandEndedAtShutdown(TCVector<CStr> _Arguments, CStr _LogName);
		CProcessLaunchActor::CSimpleLaunch fp_Command(TCVector<CStr> &&_Arguments, CStr const &_LogName) const;

		CContainerDataOptions const mp_Options;
	};
}
