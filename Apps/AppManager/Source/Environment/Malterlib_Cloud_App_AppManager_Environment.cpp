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

	// Apply the guest deferral limit to container and VM updates. Local updates use the host's package manager and count as host work.
	bool CEnvironment::f_AgentUpdateDefers() const
	{
		if (m_AgentUpdateInProgress.f_IsEmpty())
			return false;

		if (!m_Settings.f_Traits().m_bRunsInGuest)
			return true;

		return m_AgentUpdateDeferral.f_Defers(CAppManagerGuestDeferral::fs_Now());
	}

	bool CEnvironment::f_AgentUpdateDefersStop(fp64 _GuestDeferralsEnd) const
	{
		if (!m_Settings.f_Traits().m_bRunsInGuest)
			return f_AgentUpdateDefers();

		return !m_AgentUpdateInProgress.f_IsEmpty() && CAppManagerGuestDeferral::fs_Now() < _GuestDeferralsEnd;
	}

	void CEnvironment::f_ResolveHostStagingWaits()
	{
		auto Waits = fg_Move(m_OnHostStagingsEnded);
		for (auto &Promise : Waits)
			Promise.f_SetResult();
	}

	// When an explicit start or restart supersedes a pending stop, release that stop's closure immediately so file application and guest
	// work can resume.
	umint CEnvironment::f_CountExplicitStart()
	{
		for (auto *pClosure : m_FileApplyClosures)
		{
			if (pClosure->m_bEndsWithExplicitStart)
				pClosure->f_End();
		}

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
		for (auto *pClosure : m_FileApplyClosures)
		{
			if (pClosure->m_bEndsWithManualStop)
				pClosure->f_End();
		}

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
		// Before the actor exists, this ends nothing, and another request for a start can still join this one.
		m_bInstanceStartAborted = m_bStarting && m_Actor;

		if (m_Actor)
			m_Actor(&CEnvironmentActor::f_AbortStart) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to abort the start of an environment");
	}

	void CEnvironment::f_EndAgentWaits()
	{
		auto OnAgentConnected = fg_Move(m_OnAgentConnected);
		for (auto &Promise : OnAgentConnected)
			Promise.f_SetException(DMibErrorInstance("Environment '{}' is stopping"_f << m_Name));
	}

	void CEnvironment::f_EndAgentCalls(CStr const &_Error)
	{
		m_AgentLostError = _Error;

		auto AgentCallEnds = fg_Move(m_AgentCallEnds);
		m_AgentCallEnds.f_Clear();
		for (auto &fEnd : AgentCallEnds)
			fEnd(_Error);
	}

	bool CEnvironment::f_ManualStopPending() const
	{
		for (auto *pClosure : m_FileApplyClosures)
		{
			if (pClosure->m_bEndsWithExplicitStart && !pClosure->m_bEnded)
				return true;
		}

		return false;
	}

	// Refuse new file applies once stopping begins. Closing update admission by itself still permits file applies for work already
	// admitted.
	bool CEnvironment::f_RefusesFileApplies() const
	{
		return m_bStopping || m_bStartAbortRequested || f_GuestWorkClosed();
	}

	// A removal can temporarily boot a manually stopped environment. Reopen admission if an explicit start clears that manual stop.
	bool CEnvironment::f_GuestWorkClosed() const
	{
		if (m_nGuestWorkClosed || (m_nStoppedGuestWorkClosed && m_bStoppedManually))
			return true;

		if (m_FileApplyClosures.f_IsEmpty() || !m_Settings.f_Traits().m_bRunsInGuest)
			return false;

		fp64 Now = CAppManagerGuestDeferral::fs_Now();
		for (auto *pClosure : m_FileApplyClosures)
		{
			if (Now >= pClosure->m_Deadline)
				return true;
		}

		return false;
	}

	void CEnvironment::f_SetAgentUpdateInProgress(CStr &&_Description)
	{
		m_AgentUpdateDeferral.f_Update(!_Description.f_IsEmpty(), CAppManagerGuestDeferral::fs_Now());
		m_AgentUpdateInProgress = fg_Move(_Description);
	}

	CFileApplyClosure::~CFileApplyClosure()
	{
		for (auto &pEnvironment : m_Environments)
		{
			pEnvironment->m_FileApplyClosures.f_Remove(this);
			if (m_bClosed)
				--pEnvironment->m_nGuestWorkClosed;
			if (m_bUpdateAdmissionClosed)
				--pEnvironment->m_nUpdateAdmissionClosed;
		}
	}

	void CFileApplyClosure::f_AddEnvironment(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		for (auto &pEnvironment : m_Environments)
		{
			if (pEnvironment == _pEnvironment)
				return;
		}

		m_Environments.f_Insert(_pEnvironment);
		_pEnvironment->m_FileApplyClosures[this];
		if (m_bClosed)
			++_pEnvironment->m_nGuestWorkClosed;
		if (m_bUpdateAdmissionClosed)
			++_pEnvironment->m_nUpdateAdmissionClosed;
	}

	// Remove any environment left running from the batch closure so the deadline cannot later block unrelated guest work.
	void CFileApplyClosure::f_RemoveEnvironment(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		for (umint iEnvironment = 0; iEnvironment < m_Environments.f_GetLen(); ++iEnvironment)
		{
			if (m_Environments[iEnvironment] != _pEnvironment)
				continue;

			_pEnvironment->m_FileApplyClosures.f_Remove(this);
			if (m_bClosed)
				--_pEnvironment->m_nGuestWorkClosed;
			if (m_bUpdateAdmissionClosed)
				--_pEnvironment->m_nUpdateAdmissionClosed;

			m_Environments.f_Remove(iEnvironment);
			return;
		}
	}

	void CFileApplyClosure::f_Close()
	{
		if (m_bClosed || m_bEnded)
			return;

		m_bClosed = true;
		for (auto &pEnvironment : m_Environments)
			++pEnvironment->m_nGuestWorkClosed;
	}

	void CFileApplyClosure::f_CloseUpdateAdmission()
	{
		if (m_bUpdateAdmissionClosed || m_bEnded)
			return;

		m_bUpdateAdmissionClosed = true;
		for (auto &pEnvironment : m_Environments)
			++pEnvironment->m_nUpdateAdmissionClosed;
	}

	void CFileApplyClosure::f_End()
	{
		m_bEnded = true;
		m_Deadline = fp64::fs_Inf();

		if (m_bUpdateAdmissionClosed)
		{
			m_bUpdateAdmissionClosed = false;
			for (auto &pEnvironment : m_Environments)
				--pEnvironment->m_nUpdateAdmissionClosed;
		}

		if (!m_bClosed)
			return;

		m_bClosed = false;
		for (auto &pEnvironment : m_Environments)
			--pEnvironment->m_nGuestWorkClosed;
	}
}
