// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_HostMonitor.h"
#include "Malterlib_Cloud_HostMonitor_Internal.h"

#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Process/ProcessLaunchActor>

namespace NMib::NCloud
{
	using namespace NProcess;

	TCFuture<void> fg_RunApt(CStr _Application, TCVector<CStr> _Params)
	{
		TCActor<CProcessLaunchActor> LaunchActor(fg_Construct());
		auto AutoDestroy = co_await fg_AsyncDestroy(LaunchActor);

		CProcessLaunchActor::CSimpleLaunch Launch
			{
				_Application
				, _Params
				, CFile::fs_GetProgramDirectory()
				, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
			}
		;

		Launch.m_ToLog = CProcessLaunchActor::ELogFlag_Error | CProcessLaunchActor::ELogFlag_StdOut | CProcessLaunchActor::ELogFlag_StdErr;
		Launch.m_Params.m_Environment["DEBIAN_FRONTEND"] = "noninteractive";
		Launch.m_Params.m_Environment["NEEDRESTART_MODE"] = "l";

		co_await LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(Launch));

		co_return {};
	}

	TCFuture<void> CHostMonitor::CInternal::f_Patch_InstallPatches()
	{
#ifndef DPlatformFamily_Linux
		co_return {};
#else
		co_await fg_RunApt("apt-get", {"update"});
		// dpkg asks about changed configuration files even with --yes, and nothing answers it here. Keep the configuration files that were
		// changed locally and install the new versions of the others.
		co_await fg_RunApt("apt-get", {"-o", "Dpkg::Options::=--force-confdef", "-o", "Dpkg::Options::=--force-confold", "dist-upgrade", "--yes"});

		// needrestart looks for stale libraries in services and login sessions. A container without an init system runs processes outside those
		// groups. The upgrade has replaced libraries even if cleanup fails. A failed upgrade sets nothing: a failed download replaces nothing, and
		// packages are trusted to install once dpkg has started replacing files.
		// A successful upgrade counts as installing patches: an OS dependency installation that upgrades every pending package between the
		// patch check and this upgrade isn't a normal path.
		if (m_Config.m_bKernelManagedExternally)
			m_bPatchesInstalledWithExternalKernel = true;

		co_await fg_RunApt("apt-get", {"autoremove", "--yes"});

		co_return {};
#endif
	}
}
