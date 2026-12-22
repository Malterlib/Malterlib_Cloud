// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	CEnvironmentActor::CEnvironmentActor(CEnvironmentActorOptions &&_Options)
		: mp_Options(fg_Move(_Options))
	{
	}

	// Mark the instance start as aborted. The environment manager owns the registration wait and subsequent teardown.
	TCFuture<void> CEnvironmentActor::f_AbortStart()
	{
		fp_AbortStart();

		co_return {};
	}

	// Stops the instance gracefully
	TCFuture<void> CEnvironmentActor::f_StopInstance()
	{
		fp_AbortStart();

		co_return co_await fp_StopInstance();
	}

	// Abort startup and run the instance-specific force-stop operation.
	TCFuture<void> CEnvironmentActor::f_ForceStop()
	{
		fp_AbortStart();

		co_return co_await fp_ForceStop();
	}

	void CEnvironmentActor::fp_AbortStart()
	{
		mp_bStartAborted = true;
	}

	CExceptionPointer CEnvironmentActor::fp_CheckStartAborted() const
	{
		if (!mp_bStartAborted)
			return nullptr;

		return DMibErrorInstance("The start of environment '{}' was aborted"_f << mp_Options.m_Config.m_Name).f_ExceptionPointer();
	}
}
