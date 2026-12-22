// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	CEnvironment::CEnvironment(CStr const &_Name, CAppManagerActor *_pThis)
		: m_Name(_Name)
		, m_pThis(_pThis)
	{
	}

	void CEnvironment::f_SetStatus(CStr const &_Status, CAppManagerInterface::EStatusSeverity _Severity)
	{
		m_Status = _Status;
		m_StatusSeverity = _Severity;

		m_pThis->mp_pEnvironmentManager->f_SetEnvironmentSensorStatus(TCSharedPointer<CEnvironment>(fg_Explicit(this)), _Status, _Severity)
			> fg_LogError("Malterlib/Cloud/AppManager", "Failed to report environment sensor status")
		;
	}

	bool CEnvironment::f_IsStarted() const
	{
		return m_bStarted && m_AgentInterface;
	}

	// An --environment-start or --environment-restart supersedes the --environment-stops that wait, which see the start after their idle waits
	umint CEnvironment::f_CountExplicitStart()
	{
		return ++m_nExplicitStarts;
	}

	// Remember the manual-stop flag for an explicit start that clears it or overlaps a start that cleared it. Shutdown can restore the flag
	// if no explicit start has succeeded since. Count the starts that still need to retain it.
	bool CEnvironment::f_BeginStartKeepingStopMark()
	{
		if (m_bStoppedManually)
			m_nSucceededStartsAtStopMarkClear = m_nSucceededExplicitStarts;
		else if (!m_nStartsKeepingStopMark || m_nSucceededStartsAtStopMarkClear != m_nSucceededExplicitStarts)
			return false;

		++m_nStartsKeepingStopMark;
		return true;
	}

	// A manual stop supersedes a waiting restart. Release the restart's closure before the restart next resumes.
	void CEnvironment::f_CountManualStopRequest()
	{
		++m_nManualStopRequests;
	}

	void CEnvironment::f_AbortStart()
	{
		m_bStartAbortRequested = true;

		f_AbortInstanceStart();
	}

	// Tell the instance actor to abort preparation or startup. Removal and shutdown handle manager-side cancellation and teardown
	// separately.
	void CEnvironment::f_AbortInstanceStart()
	{
		if (m_Actor)
			m_Actor(&CEnvironmentActor::f_AbortStart) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to abort the start of an environment");
	}

	void CEnvironment::f_EndAgentCalls(CStr const &_Error)
	{
		m_AgentLostError = _Error;

		auto AgentCallEnds = fg_Move(m_AgentCallEnds);
		m_AgentCallEnds.f_Clear();
		for (auto &fEnd : AgentCallEnds)
			fEnd(_Error);
	}

	bool CEnvironment::f_GuestWorkClosed() const
	{
		return m_nGuestWorkClosed != 0;
	}
}
