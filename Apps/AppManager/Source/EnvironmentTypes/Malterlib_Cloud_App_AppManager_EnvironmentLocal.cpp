// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Cryptography/RandomID>

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentLocal.h"

namespace NMib::NCloud::NAppManager
{
	CLocalEnvironmentActor::CLocalEnvironmentActor(CEnvironmentActorOptions &&_Options)
		: CEnvironmentActor(fg_Move(_Options))
		, mp_AgentProcess(mp_Options)
	{
	}

	TCFuture<CPreparedEnvironment> CLocalEnvironmentActor::f_Prepare(CEnvironmentAgentParams _Agent)
	{
		mp_Agent = fg_Move(_Agent);

		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					(
						g_Dispatch(BlockingActorCheckout) / [StateDirectory = fp_StateDirectory()]()
						{
							CFile::fs_CreateDirectory(StateDirectory);
						}
					)
					% "Failed to create environment agent working directory"
				)
			;
		}

		mp_LaunchID = fg_RandomID();

		co_return CPreparedEnvironment{.m_State = mp_State, .m_LaunchID = mp_LaunchID};
	}

	TCFuture<void> CLocalEnvironmentActor::f_Launch()
	{
		if (auto pException = fp_CheckStartAborted())
			co_return pException;

		CStr StateDirectory = fp_StateDirectory();

		CEnvironmentAgentProcess::CLaunch Launch;
		Launch.m_LaunchID = mp_LaunchID;
		Launch.m_Params = CProcessLaunchParams::fs_LaunchExecutable(mp_Agent.m_Executable, fg_CreateVector<CStr>("--daemon-run-standalone", "--log-to-stderr"), StateDirectory, nullptr);
		Launch.m_Params.m_Environment["HOME"] = StateDirectory + "/.home";
		Launch.m_Params.m_Environment["TMPDIR"] = StateDirectory + "/.tmp";

		co_return co_await mp_AgentProcess.f_Launch(fg_Move(Launch), mp_Agent.m_Address);
	}

	TCFuture<void> CLocalEnvironmentActor::fp_StopInstance(bool _bGuestShutsDown)
	{
		co_return co_await mp_AgentProcess.f_Stop();
	}

	TCFuture<void> CLocalEnvironmentActor::fp_ForceStop()
	{
		co_return co_await mp_AgentProcess.f_TerminateProcessTree();
	}

	TCFuture<void> CLocalEnvironmentActor::fp_Destroy()
	{
		co_await mp_AgentProcess.f_Destroy();

		co_return co_await CActor::fp_Destroy();
	}

	// Keep state outside the agent executable directory because deployments replace the executable files.
	CStr CLocalEnvironmentActor::fp_StateDirectory() const
	{
		return mp_Options.m_Config.m_StorageDirectory / "State";
	}
}
