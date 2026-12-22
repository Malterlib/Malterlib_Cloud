// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

#ifdef DPlatformFamily_Linux
namespace NMib::NCloud::NAppManager
{
	// Grant capabilities on a blocking actor. A missing tool or unsupported filesystem can leave the application running without the grant.
	// Check the executable and its parent components below the application directory, including for Local agents.
	void CAppManagerActor::CEnvironmentAgentRole::fsp_SetLowPortExecutableCapabilities(CStr const &_Directory, TCVector<CStr> const &_LowPortExecutables)
	{
		for (auto &Executable : _LowPortExecutables)
		{
			try
			{
				CStr ExecutablePath = fg_AppManager_LowPortExecutablePath(_Directory, Executable);
				if (ExecutablePath.f_IsEmpty())
					continue;

				CProcessLaunch::fs_LaunchTool("setcap", {"cap_net_bind_service=ep", ExecutablePath});
			}
			catch (CException const &_Exception)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Warning
						, "Failed to set up low port executable support running 'setcap cap_net_bind_service=ep {}': {}"
						, _Directory / Executable
						, _Exception
					)
				;
			}
		}
	}
}
#endif
