// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	CEnvironmentLease::CEnvironmentLease(CEnvironment &_Environment, umint CEnvironment:: *_pCount)
		: mp_pEnvironment(fg_Explicit(&_Environment))
		, mp_pCount(_pCount)
	{
		++(_Environment.*_pCount);
	}

	CEnvironmentLease::CEnvironmentLease(CEnvironmentLease &&_Other)
		: mp_pEnvironment(fg_Move(_Other.mp_pEnvironment))
		, mp_pCount(_Other.mp_pCount)
	{
	}

	CEnvironmentLease::~CEnvironmentLease()
	{
		f_Release();
	}

	CEnvironmentLease &CEnvironmentLease::operator = (CEnvironmentLease &&_Other)
	{
		if (this == &_Other)
			return *this;

		f_Release();
		mp_pEnvironment = fg_Move(_Other.mp_pEnvironment);
		mp_pCount = _Other.mp_pCount;

		return *this;
	}

	void CEnvironmentLease::f_Release()
	{
		auto pEnvironment = fg_Move(mp_pEnvironment);
		if (!pEnvironment)
			return;

		--((*pEnvironment).*mp_pCount);
	}

	CEnvironmentLease CEnvironment::f_HoldForInstall()
	{
		return CEnvironmentLease(*this, &CEnvironment::m_nPendingInstalls);
	}

	CEnvironmentLease CEnvironment::f_HoldForScript()
	{
		return CEnvironmentLease(*this, &CEnvironment::m_nRunningScripts);
	}

	CEnvironmentLease CEnvironment::f_HoldForStopWait()
	{
		return CEnvironmentLease(*this, &CEnvironment::m_nStopsWaitingForStart);
	}

	CEnvironmentLease CEnvironment::f_CloseUpdateAdmission()
	{
		return CEnvironmentLease(*this, &CEnvironment::m_nUpdateAdmissionClosed);
	}

	CEnvironmentLease CEnvironment::f_CloseGuestWork()
	{
		return CEnvironmentLease(*this, &CEnvironment::m_nGuestWorkClosed);
	}
}
