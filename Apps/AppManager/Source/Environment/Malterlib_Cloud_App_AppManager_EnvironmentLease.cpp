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

		if (--((*pEnvironment).*mp_pCount) == 0 && mp_pCount == &CEnvironment::m_nHostStagings)
			pEnvironment->f_ResolveHostStagingWaits();
	}

	CEnvironmentLease CEnvironment::f_HoldForInstall()
	{
		return CEnvironmentLease(*this, &CEnvironment::m_nPendingInstalls);
	}

	CEnvironmentLease CEnvironment::f_HoldForInstallGuestWait()
	{
		return CEnvironmentLease(*this, &CEnvironment::m_nPendingInstallGuestWaits);
	}

	CEnvironmentLease CEnvironment::f_HoldForHostStaging()
	{
		return CEnvironmentLease(*this, &CEnvironment::m_nHostStagings);
	}

	CEnvironmentLease CEnvironment::f_HoldForFileApply()
	{
		return CEnvironmentLease(*this, &CEnvironment::m_nFileApplies);
	}

	CEnvironmentLease CEnvironment::f_HoldForScript()
	{
		return CEnvironmentLease(*this, &CEnvironment::m_nRunningScripts);
	}

	CEnvironmentLease CEnvironment::f_HoldForStorageRemoval()
	{
		return CEnvironmentLease(*this, &CEnvironment::m_nStorageRemovals);
	}

	CEnvironmentLease CEnvironment::f_HoldForRestart()
	{
		return CEnvironmentLease(*this, &CEnvironment::m_nRestartsPending);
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

	CEnvironmentLease CEnvironment::f_CloseGuestWorkWhileStopped()
	{
		return CEnvironmentLease(*this, &CEnvironment::m_nStoppedGuestWorkClosed);
	}
}
