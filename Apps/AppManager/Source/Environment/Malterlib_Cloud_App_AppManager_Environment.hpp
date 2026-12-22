// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

namespace NMib::NCloud::NAppManager
{
	// Start a call to the agent or an application in the environment unless the agent is lost, and return its result, or end the wait when
	// the agent is lost. The call itself can stay out until the host timeout.
	template <typename tf_CResult, typename tf_FCall>
	TCFuture<tf_CResult> CEnvironment::f_EndWithAgent(tf_FCall &&_fCall)
	{
		TCPromiseFuturePair<tf_CResult> Result;

		if (!m_AgentLostError.f_IsEmpty())
		{
			Result.m_Promise.f_SetException(DMibErrorInstance(m_AgentLostError));

			return fg_Move(Result.m_Future);
		}

		uint64 iCall = ++m_iAgentCall;
		m_AgentCallEnds[iCall] = [Promise = Result.m_Promise](CStr const &_Error)
			{
				Promise.f_SetException(DMibErrorInstance(_Error));
			}
		;

		_fCall() > [pThis = TCSharedPointer<CEnvironment>(fg_Explicit(this)), iCall, Promise = fg_Move(Result.m_Promise)](TCAsyncResult<tf_CResult> &&_Result)
			{
				if (pThis->m_AgentCallEnds.f_Remove(iCall))
					Promise.f_SetResult(fg_Move(_Result));
				else if (!_Result)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "A call to the lost agent of environment '{}' failed: {}", pThis->m_Name, _Result.f_GetExceptionStr());
			}
		;

		return fg_Move(Result.m_Future);
	}
}
