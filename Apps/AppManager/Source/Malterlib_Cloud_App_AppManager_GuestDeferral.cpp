// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	// Resume a deferral's original budget if the guest becomes active again before the cooldown expires. Repeated short pauses cannot reset
	// it.
	void CAppManagerGuestDeferral::f_Update(bool _bActive, fp64 _Now)
	{
		if (_bActive == m_bActive)
			return;

		m_bActive = _bActive;

		if (!_bActive)
		{
			m_Finished = _Now;
			m_bFinished = true;
			return;
		}

		bool bContinues = m_bFinished && _Now - m_Finished < mc_LimitSeconds;
		if (!bContinues)
			m_Start = _Now;
	}

	bool CAppManagerGuestDeferral::f_Defers(fp64 _Now) const
	{
		return m_bActive && _Now - m_Start < mc_LimitSeconds;
	}

	fp64 CAppManagerGuestDeferral::f_End() const
	{
		return m_Start + mc_LimitSeconds;
	}

	fp64 CAppManagerGuestDeferral::fs_Now()
	{
		return fp64(NTime::CSystem_Time::fs_GetTimerValue()) * NTime::CSystem_Time::fs_TimerFrequencyReciprocal();
	}
}
