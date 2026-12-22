// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	CEnvironmentActor::CEnvironmentActor(CEnvironmentActorOptions &&_Options)
		: mp_Options(fg_Move(_Options))
		, mp_State(mp_Options.m_Config.m_State)
	{
	}

	TCFuture<CEnvironmentAgentSetup> CEnvironmentActor::f_SetupAgent()
	{
		co_return CEnvironmentAgentSetup{.m_State = mp_State};
	}

	TCFuture<CStr> CEnvironmentActor::f_GetAgentLog()
	{
		co_return {};
	}

	// Tell bootstrap when the agent connects so it can stop making new installation attempts.
	TCFuture<void> CEnvironmentActor::f_SetAgentConnected(bool _bConnected)
	{
		co_return {};
	}

	// Mark the instance start as aborted. The environment manager owns the registration wait and subsequent teardown.
	TCFuture<void> CEnvironmentActor::f_AbortStart()
	{
		fp_AbortStart();

		co_return {};
	}

	// With _bGuestShutsDown, wait for the guest to power off after accepting the shutdown request before trying a host stop.
	TCFuture<void> CEnvironmentActor::f_StopInstance(bool _bGuestShutsDown)
	{
		fp_AbortStart();

		co_return co_await fp_StopInstance(_bGuestShutsDown);
	}

	// Abort startup and run the instance-specific force-stop operation. The environment manager requests container termination separately.
	TCFuture<void> CEnvironmentActor::f_ForceStop()
	{
		fp_AbortStart();

		co_return co_await fp_ForceStop();
	}

	void CEnvironmentActor::fp_AbortStart()
	{
		mp_bStartAborted = true;
	}

	void CEnvironmentActor::fp_SetStatus(CStr const &_Status)
	{
		mp_Options.m_Events.m_fOnStatus(_Status, CAppManagerInterface::EStatusSeverity_Warning)
			> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to report the status of an environment")
		;
	}

	CExceptionPointer CEnvironmentActor::fp_CheckStartAborted() const
	{
		if (!mp_bStartAborted)
			return nullptr;

		return DMibErrorInstance("The start of environment '{}' was aborted"_f << mp_Options.m_Config.m_Name).f_ExceptionPointer();
	}
}
