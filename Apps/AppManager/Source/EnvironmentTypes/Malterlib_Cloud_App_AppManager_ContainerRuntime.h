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
		CContainerRuntime(CEnvironmentSettings const &_Settings, CStr const &_RootDirectory);

		static bool fs_UsesColimaSystem(CEnvironmentSettings const &_Settings);
		static bool fs_ManagesAppleContainerSystem();
		static CStr fs_ColimaAppRoot(CStr const &_RootDirectory);
		static CStr fs_AppleContainerAppRoot(CStr const &_RootDirectory);

		bool f_IsAppleContainer() const;
		bool f_UsesAgentSocket() const;
		CProcessLaunchParams f_LaunchParams(TCVector<CStr> &&_Arguments, CStr const &_WorkingDirectory) const;
		CProcessLaunchActor::CSimpleLaunch f_Command(TCVector<CStr> &&_Arguments, CStr const &_LogName) const;
		TCVector<CStr> f_ShellCommandPrefix() const;
		bool f_ReportsMissingContainer(CStr const &_ErrorOutput) const;
		bool f_ReportsMissingVolume(CStr const &_ErrorOutput) const;

		CStr m_Executable;
		CStr m_RootDirectory;
		bool m_bColimaSystem = false;
		bool m_bAppleContainerSystem = false;
	};
}
