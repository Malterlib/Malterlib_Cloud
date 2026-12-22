// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

namespace NMib::NCloud::NAppManager
{
	// Return the future's result or end the wait when shutdown starts. The operation itself can still run.
	template <typename tf_CResult>
	NConcurrency::TCFuture<tf_CResult> CShutdownController::f_EndAtShutdown(NConcurrency::TCFuture<tf_CResult> &&_Future)
	{
		NConcurrency::TCPromiseFuturePair<tf_CResult> Result;

		uint64 iWait = ++mp_iCallback;
		if (mp_bShuttingDown)
			Result.m_Promise.f_SetException(fsp_ShuttingDownError());
		else
		{
			mp_EndWaits[iWait] = [Promise = Result.m_Promise]
				{
					Promise.f_SetException(fsp_ShuttingDownError());
				}
			;
		}

		fg_Move(_Future) > [this, iWait, Promise = fg_Move(Result.m_Promise)](NConcurrency::TCAsyncResult<tf_CResult> &&_Result)
			{
				if (mp_EndWaits.f_Remove(iWait))
					Promise.f_SetResult(fg_Move(_Result));
				else if (!_Result)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Work that the shutdown didn't wait for failed: {}", _Result.f_GetExceptionStr());
			}
		;

		return fg_Move(Result.m_Future);
	}
}
