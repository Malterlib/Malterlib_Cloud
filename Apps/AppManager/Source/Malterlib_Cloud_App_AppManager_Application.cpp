// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"
#include <Mib/Concurrency/LogError>

namespace NMib::NCloud::NAppManager
{
	void CAppManagerActor::CApplication::f_Clear()
	{
		m_ProcessLaunch.f_Set<0>();
		m_ProcessLaunchSubscription.f_Clear();
		f_ClearEnvironmentLaunch();
		m_bLaunched = false;
	}

	void CAppManagerActor::CApplication::f_ClearEnvironmentLaunch()
	{
		m_pLaunchedEnvironment = nullptr;
		m_EnvironmentTicketID.f_Clear();
		m_EnvironmentTicketSubscription = {};
	}

	void CAppManagerActor::CApplication::f_ResolveLaunchStopWaits()
	{
		auto OnLaunchStopWaitEnd = fg_Move(m_OnLaunchStopWaitEnd);
		for (auto &Promise : OnLaunchStopWaitEnd)
			Promise.f_SetResult();
	}

	void CAppManagerActor::CApplication::f_AbortPendingLaunches()
	{
		f_ResolveLaunchStopWaits();

		for (auto &fOnFinished : m_OnLaunchFinished)
			fOnFinished(true);
		m_OnLaunchFinished.f_Clear();
		for (auto &Promise : m_OnRegisterDistributedApp)
			Promise.f_SetException(DMibErrorInstance("Aborted launch"));
		for (auto &Promise : m_OnStartedDistributedApp)
			Promise.f_SetException(DMibErrorInstance("Aborted launch"));

		if (m_pEnvironmentStartupEnd && !m_pEnvironmentStartupEnd->f_IsSet())
			m_pEnvironmentStartupEnd->f_SetException(DMibErrorInstance("Aborted launch"));

		m_OnRegisterDistributedApp.f_Clear();
		m_OnStartedDistributedApp.f_Clear();
	}

	void CAppManagerActor::CApplication::f_Delete()
	{
		f_AbortPendingLaunches();
		f_Clear();

		fg_Move(m_StatusSensorReporterSequencer).f_Destroy() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy application status reporter sequencer");
		fg_Move(m_StatusSensorReporter.m_fReportReadings).f_Destroy() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy application status reporter");

		m_bDeleted = true;
		m_pDeletedFlag->f_Store(true);
		m_pParentApplication = nullptr;
		m_ChildrenLink.f_Unlink();
		for (auto &Child : m_Children)
			Child.m_pParentApplication = nullptr;
		m_Children.f_Clear();

		// A stop that waits for the stop of this application can be what that one waits for
		{
			auto OnStops = fg_Move(m_OnStops);
			for (auto &OnStop : OnStops)
				OnStop.f_SetResult();
		}

		{
			auto OnEnvironmentStopFinished = fg_Move(m_OnEnvironmentStopFinished);
			for (auto &OnFinished : OnEnvironmentStopFinished)
				OnFinished.f_SetResult();
		}

		{
			auto OnOperationInProgressFinished = fg_Move(m_OnOperationInProgressFinished);
			for (auto &OnFinished : OnOperationInProgressFinished)
				OnFinished.f_SetResult();
		}
	}

	bool CAppManagerActor::CApplication::f_NeedsEncryption() const
	{
		if (!m_Settings.m_EncryptionStorage.f_IsEmpty())
			return true;
		if (m_pParentApplication && m_pParentApplication->f_NeedsEncryption())
			return true;
		return false;
	}

	bool CAppManagerActor::CApplication::f_EncryptionOpened() const
	{
		if (m_pParentApplication && !m_pParentApplication->f_EncryptionOpened())
			return false;

		if (m_Settings.m_EncryptionStorage.f_IsEmpty())
			return true;

		return m_bEncryptionOpened;
	}

	bool CAppManagerActor::CApplication::f_EncryptionClosing() const
	{
		if (m_pParentApplication && m_pParentApplication->f_EncryptionClosing())
			return true;

		return m_bClosingEncryption;
	}

	bool CAppManagerActor::CApplication::f_IsRemoving() const
	{
		return m_bDeleted || m_bForceRemoving || f_IsParentRemoved();
	}

	// The child of a removed parent stays registered and continues when the parent is added again
	bool CAppManagerActor::CApplication::f_IsParentRemoved() const
	{
		return !m_bDeleted && !m_bForceRemoving && f_IsChildApp() && (!m_pParentApplication || m_pParentApplication->m_bForceRemoving);
	}

	bool CAppManagerActor::CApplication::f_IsChildApp() const
	{
		return !m_Settings.m_ParentApplication.f_IsEmpty();
	}

	// Return the platform only when a non-self-update application is named SelfUpdate.<Platform> and its installed version matches that
	// platform.
	CStr CAppManagerActor::CApplication::f_AgentDistributionPlatform() const
	{
		if (m_Settings.m_bSelfUpdateSource || !m_Name.f_StartsWith("SelfUpdate."))
			return {};

		CStr Platform = m_Name.f_Extract(CStr("SelfUpdate.").f_GetLen());
		if (Platform != m_LastInstalledVersion.m_Platform)
			return {};

		return Platform;
	}

	bool CAppManagerActor::CApplication::f_IsLaunched() const
	{
		return m_bLaunching || !m_ProcessLaunch.f_IsOfType<void>() || m_bLaunched;
	}

	bool CAppManagerActor::CApplication::f_InProgressWaitsOnlyForGuest() const
	{
		auto fHostWork = [](CApplication const &_Application)
			{
				return _Application.m_bOperationInProgress && !_Application.m_nGuestWaits;
			}
		;

		if (fHostWork(*this))
			return false;

		if (m_pParentApplication && fHostWork(*m_pParentApplication))
			return false;

		for (auto &Child : m_Children)
		{
			if (fHostWork(Child))
				return false;
		}

		return true;
	}

	bool CAppManagerActor::CApplication::f_IsInProgress() const
	{
		if (m_bOperationInProgress)
			return true;

		if (m_pParentApplication && m_pParentApplication->m_bOperationInProgress)
			return true;

		for (auto &Child : m_Children)
		{
			if (Child.m_bOperationInProgress)
				return true;
		}

		return false;
	}

	TCFuture<void> CAppManagerActor::CApplication::f_InProgressWait()
	{
		if (m_bOperationInProgress)
			return m_OnOperationInProgressFinished.f_Insert().f_Future();

		if (m_pParentApplication && m_pParentApplication->m_bOperationInProgress)
			return m_pParentApplication->m_OnOperationInProgressFinished.f_Insert().f_Future();

		for (auto &Child : m_Children)
		{
			if (Child.m_bOperationInProgress)
				return Child.m_OnOperationInProgressFinished.f_Insert().f_Future();
		}

		DNeverGetHere;

		return {};
	}

	CStr CAppManagerActor::CApplication::f_InProgressDescription() const
	{
		if (m_bOperationInProgress)
			return m_OperationInProgressDescription;

		if (m_pParentApplication && m_pParentApplication->m_bOperationInProgress)
			return m_pParentApplication->m_OperationInProgressDescription;

		for (auto &Child : m_Children)
		{
			if (Child.m_bOperationInProgress)
				return Child.m_OperationInProgressDescription;
		}

		DNeverGetHere;

		return {};
	}

	fp64 CAppManagerActor::CApplication::f_InProgressTime() const
	{
		if (m_bOperationInProgress)
			return m_OperationInProgressStopwatch.f_GetTime();

		if (m_pParentApplication && m_pParentApplication->m_bOperationInProgress)
			return m_pParentApplication->m_OperationInProgressStopwatch.f_GetTime();

		for (auto &Child : m_Children)
		{
			if (Child.m_bOperationInProgress)
				return Child.m_OperationInProgressStopwatch.f_GetTime();
		}

		DNeverGetHere;

		return {};
	}

	CActorSubscription CAppManagerActor::CApplication::f_SetInProgress(CStr const &_Description)
	{
		DRequire(!f_IsInProgress());
		m_bOperationInProgress = true;
		m_OperationInProgressDescription = _Description;
		m_OperationInProgressStopwatch.f_Start();
		return g_ActorSubscription / [pThis = m_pThis, pApplication = TCSharedPointer<CApplication>(fg_Explicit(this))]
			{
				DCheck(pApplication->m_bOperationInProgress);
				pApplication->m_bOperationInProgress = false;
				auto OnOperationInProgressFinished = fg_Move(pApplication->m_OnOperationInProgressFinished);
				for (auto &OnFinished : OnOperationInProgressFinished)
					OnFinished.f_SetResult();

				pThis->fp_UpdateApplicationDependencies();
			}
		;
	}

	static constexpr double gc_InProgressWaitTimeout = 120_seconds;

	TCFuture<CActorSubscription> CAppManagerActor::fp_SetInProgressWithWait(TCSharedPointer<CApplication> _pApplication, CStr _Description)
	{
		if (_pApplication->f_IsInProgress())
		{
			CStopwatch WaitTime{true};
			fp64 TimeoutTime = gc_InProgressWaitTimeout;
			while (_pApplication->f_IsInProgress())
			{
				CStr ErrorMessage = "Timed out waiting for in progress application operation to finish: {}"_f << _pApplication->f_InProgressDescription();
				auto Timeout = TimeoutTime - WaitTime.f_GetTime();
				if (Timeout < 0.001)
					co_return DMibErrorInstance(ErrorMessage);

				co_await _pApplication->f_InProgressWait().f_Timeout(Timeout - WaitTime.f_GetTime(), ErrorMessage);

				if (_pApplication->m_bDeleted)
					co_return DMibErrorInstance("Application was deleted while waiting for in progress operation to finish");
			}
		}

		// A forced removal can end the current operation before deleting the application. Do not start a queued operation in its place.
		if (_pApplication->m_bForceRemoving)
			co_return DMibErrorInstance("Application is being deleted");

		co_return _pApplication->f_SetInProgress(_Description);
	}

	void CAppManagerActor::fp_ReportInProgress(TCSharedPointer<CCommandLineControl> const &_pCommandLine, CStr const &_ApplicationName)
	{
		auto *pApplication = mp_Applications.f_FindEqual(_ApplicationName);
		if (!pApplication || !(*pApplication)->f_IsInProgress())
			return;

		*_pCommandLine
			%= "Application has an operation '{}' that has been in progress for {}. Will wait for operation to finish for {} before timing out.\n"_f
			<< (*pApplication)->f_InProgressDescription()
			<< NTime::fg_SecondsDurationToHumanReadable((*pApplication)->f_InProgressTime())
			<< NTime::fg_SecondsDurationToHumanReadable(gc_InProgressWaitTimeout)
		;
	}

	CStr CAppManagerActor::CApplication::f_GetDirectory() const
	{
		if (!m_DirectoryOverride.f_IsEmpty())
			return m_DirectoryOverride;

		if (f_IsChildApp())
			return fg_Format("{}/App/{}/{}", m_pThis->mp_State.m_RootDirectory, m_Settings.m_ParentApplication, m_Name);
		else
			return fg_Format("{}/App/{}", m_pThis->mp_State.m_RootDirectory, m_Name);
	}

	TCFuture<uint32> CAppManagerActor::CApplication::f_CloseEncryption(uint32 _Status)
	{
		return fg_CallSafe
			(
				TCFunctionMovable<TCFuture<uint32> ()>
				(
					[this, _Status, pApplication = TCSharedPointer<CApplication>(fg_Explicit(this))]() -> TCFuture<uint32>
					{
						if (m_Settings.m_EncryptionStorage.f_IsEmpty() || !m_bEncryptionOpened)
							co_return _Status;

						auto CloseResult = co_await m_pThis->fp_ChangeEncryption(pApplication, EEncryptOperation_Close, false).f_Wrap();

						// Skip automatic updates while environment storage is closing. After a failed unmount or device close, check
						// whether the filesystem is still mounted before treating it as open.
						if (!CloseResult)
						{
							if (!m_bEncryptionOpened)
							{
								m_bClosingEncryption = false;
								co_return CloseResult.f_GetException();
							}

							auto BlockingActorCheckout = fg_BlockingActor();
							auto MountedResult = co_await
								(
									g_Dispatch(BlockingActorCheckout) / [Directory = f_GetDirectory()]() -> bool
									{
										for (auto &Mount : CFile::fs_GetMounts(EFileMountType_Block | EFileMountType_Special | EFileMountType_Local | EFileMountType_Remote))
										{
											if (Mount == Directory)
												return true;
										}

										return false;
									}
								)
								.f_Wrap()
							;

							if (!MountedResult)
							{
								DMibLogWithCategory
									(
										Malterlib/Cloud/AppManager
										, Error
										, "Failed to check whether the encrypted storage of '{}' is still mounted: {}"
										, m_Name
										, MountedResult.f_GetExceptionStr()
									)
								;
							}

							m_bClosingEncryption = false;
							if (m_bEncryptionOpened)
								m_pThis->fp_AppEncryptionStateChanged(pApplication, MountedResult && *MountedResult);
							else
								m_pThis->fp_UpdateApplicationDependencies();

							co_return CloseResult.f_GetException();
						}

						m_bClosingEncryption = false;

						co_return _Status;
					}
				)
			)
		;
	}

	void CAppManagerActor::fp_AppLaunchStateChanged(TCSharedPointer<CApplication> const &_pApplication, CStr const &_State, CAppManagerInterface::EStatusSeverity _Severity)
	{
		fp_SetAppLaunchStatus(_pApplication, _State, _Severity);
		fp_UpdateApplicationDependencies();
	}
}
