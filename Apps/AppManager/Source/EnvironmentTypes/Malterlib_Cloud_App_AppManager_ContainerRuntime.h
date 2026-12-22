// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Process/ProcessLaunchActor>

#include "../Environment/Malterlib_Cloud_App_AppManager_EnvironmentSettings.h"

namespace NMib::NCloud::NAppManager
{
	constexpr ch8 const *gc_pContainerDataRoot = "/opt/Malterlib/Data";
	constexpr ch8 const *gc_pContainerAgentRoot = "/opt/Malterlib/Agent";

	struct CContainerRuntime
	{
		CContainerRuntime() = default;
		CContainerRuntime(CStr const &_RootDirectory);

		CProcessLaunchParams f_LaunchParams(TCVector<CStr> &&_Arguments, CStr const &_WorkingDirectory) const;
		CProcessLaunchActor::CSimpleLaunch f_Command(TCVector<CStr> &&_Arguments, CStr const &_LogName) const;
		bool f_ReportsMissingContainer(CStr const &_ErrorOutput) const;

		CStr m_Executable = "docker";
		CStr m_RootDirectory;
	};
}
