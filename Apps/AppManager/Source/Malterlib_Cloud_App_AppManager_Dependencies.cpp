// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

#include <Mib/Concurrency/LogError>

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::CApplication::f_GetDependents() const -> TCVector<TCSharedPointer<CApplication>>
	{
		TCVector<TCSharedPointer<CApplication>> Return;

		for (auto &pApplication : m_pThis->mp_Applications)
		{
			auto &Application = *pApplication;
			if (Application.m_Settings.m_Dependencies.f_FindEqual(m_Name))
				Return.f_Insert(pApplication);
		}

		return Return;
	}

	bool CAppManagerActor::CApplication::f_LaunchOpensEncryption() const
	{
		return !f_IsChildApp()
			&& !m_Settings.m_EncryptionStorage.f_IsEmpty()
			&& !m_bClosingEncryption
			&& !m_bPreventLaunch_User
			&& !m_bPreventLaunch_Update
			&& !m_bPreventLaunch_DelayAfterFailure
		;
	}

	// The removal stops everything that depends on the application, also through other applications. Count that, since a launch that ends because of it
	// can return after the application was added again. Returns the application and what it stops.
	auto CAppManagerActor::CApplication::f_CountRemovalInDependents() -> TCVector<TCSharedPointer<CApplication>>
	{
		TCSet<CApplication *> Visited;
		Visited[this];

		TCVector<CApplication *> ToVisit = {this};
		while (!ToVisit.f_IsEmpty())
		{
			auto pApplication = ToVisit.f_PopBack();

			auto fVisit = [&](CApplication &_Stopped)
				{
					if (!Visited(&_Stopped).f_WasCreated())
						return;

					++_Stopped.m_nDependencyRemovals;
					ToVisit.f_Insert(&_Stopped);
				}
			;

			for (auto &pDependent : pApplication->f_GetDependents())
				fVisit(*pDependent);

			for (auto &Child : pApplication->m_Children)
				fVisit(Child);
		}

		TCVector<TCSharedPointer<CApplication>> Stopped;
		for (auto *pStopped : Visited)
			Stopped.f_Insert(TCSharedPointer<CApplication>(fg_Explicit(pStopped)));

		return Stopped;
	}

	// An update can add a dependency after the removal has looked for the applications that it stops.
	bool CAppManagerActor::CApplication::f_IsStoppedByRemoval() const
	{
		if (m_nForcedRemovals)
			return true;

		for (auto &Dependency : m_Settings.m_Dependencies)
		{
			auto *pDependency = m_pThis->mp_Applications.f_FindEqual(Dependency);
			if (pDependency && (*pDependency)->m_bForceRemoving)
				return true;
		}

		return false;
	}

	bool CAppManagerActor::CApplication::f_DependenciesSatisfied(CStr &o_State, CAppManagerInterface::EStatusSeverity &o_Severity, bool &o_bNeedsEncryption) const
	{
		// The removal stops this application, but waits for other work first
		if (f_IsStoppedByRemoval())
		{
			o_State = "An application that this one depends on is being removed";
			o_Severity = CAppManagerInterface::EStatusSeverity_Error;
			return false;
		}

		if (m_bPreventLaunch_User)
		{
			o_State = "Prevented launch because application was previously manually stopped";
			o_Severity = CAppManagerInterface::EStatusSeverity_Warning;
			return false;
		}

		if (m_bPreventLaunch_Update)
		{
			o_State = "Prevented launch because update previously failed";
			o_Severity = CAppManagerInterface::EStatusSeverity_Error;
			return false;
		}

		if (m_bPreventLaunch_DelayAfterFailure)
		{
			o_State = "Prevented launch because of previous failure";
			o_Severity = CAppManagerInterface::EStatusSeverity_Error;
			return false;
		}

		if (!m_Settings.m_LaunchEnvironment.f_IsEmpty())
		{
			auto *pEnvironment = m_pThis->mp_pEnvironmentManager->m_Environments.f_FindEqual(m_Settings.m_LaunchEnvironment);
			if (pEnvironment && (*pEnvironment)->m_bStoppedManually)
			{
				o_State = fg_Format("Environment '{}' was stopped. Start it with --environment-start.", m_Settings.m_LaunchEnvironment);
				o_Severity = CAppManagerInterface::EStatusSeverity_Warning;
				return false;
			}

			// An application without an executable does not need to start its environment. Its other dependencies still apply.
			bool bLaunchStartsEnvironment = !m_Settings.m_Executable.f_IsEmpty() && !m_Settings.m_bSelfUpdateSource;

			CStr StorageError;
			CAppManagerInterface::EStatusSeverity StorageSeverity;

			// A root application can open the same encrypted storage its environment needs. Let the launch open that storage before waiting
			// for the environment.
			bool bLaunchOpensEncryption = f_LaunchOpensEncryption();
			bool bLaunchOpensStorage = false;
			if (pEnvironment && bLaunchOpensEncryption)
			{
				auto pEnvironmentParent = m_pThis->mp_pEnvironmentManager->f_GetEnvironmentParentApplication(**pEnvironment);
				CApplication const *pStorageApplication = pEnvironmentParent.f_Get();
				if (pStorageApplication && pStorageApplication->f_IsChildApp())
					pStorageApplication = pStorageApplication->m_pParentApplication;

				bLaunchOpensStorage = pStorageApplication == this;
			}

			if
			(
				bLaunchStartsEnvironment
				&& pEnvironment
				&&
				(
					(!bLaunchOpensStorage && !m_pThis->mp_pEnvironmentManager->f_EnvironmentStorageReady(**pEnvironment, StorageError, StorageSeverity))
					||
					(
						!(*pEnvironment)->f_IsStarted()
						&& !m_pThis->mp_pEnvironmentManager->f_EnvironmentMountsReady(**pEnvironment, StorageError, StorageSeverity, bLaunchOpensEncryption ? this : nullptr)
					)
				)
			)
			{
				o_State = fg_Format("Waiting for the storage of environment '{}': {}", m_Settings.m_LaunchEnvironment, StorageError);
				o_Severity = StorageSeverity;
				return false;
			}

			// A restart stops what starts before its own stop
			bool bRestarts = pEnvironment && (*pEnvironment)->m_nRestartsPending && !(*pEnvironment)->f_IsStarted();
			if (pEnvironment && ((*pEnvironment)->m_bStopping || (*pEnvironment)->m_bRemoving || bRestarts))
			{
				o_State = fg_Format("Waiting for an operation on environment '{}'", m_Settings.m_LaunchEnvironment);
				o_Severity = CAppManagerInterface::EStatusSeverity_Warning;
				return false;
			}

			if (pEnvironment && (*pEnvironment)->m_bReplacingContainerAfterPull)
			{
				o_State = fg_Format("Waiting for the pull of environment '{}'", m_Settings.m_LaunchEnvironment);
				o_Severity = CAppManagerInterface::EStatusSeverity_Warning;
				return false;
			}
		}

		if (f_IsChildApp())
		{
			if (!m_pParentApplication)
			{
				o_State = "Parent application does not exist";
				o_Severity = CAppManagerInterface::EStatusSeverity_Error;
				return false;
			}

			if (m_pParentApplication->m_bForceRemoving)
			{
				o_State = "Parent application is being removed";
				o_Severity = CAppManagerInterface::EStatusSeverity_Warning;
				return false;
			}

			if (f_NeedsEncryption())
			{
				o_bNeedsEncryption = true;
				if (!f_EncryptionOpened())
				{
					o_State = "Parent application encryption not yet opened";
					o_Severity = CAppManagerInterface::EStatusSeverity_Warning;
					return false;
				}
			}

			if (m_pParentApplication->m_LaunchStatusSeverity != CAppManagerInterface::EStatusSeverity_None)
			{
				o_State = fg_Format("Parent application '{}' not yet launched: {}", m_pParentApplication->m_Name, m_pParentApplication->m_LaunchStatus);
				o_Severity = m_pParentApplication->m_LaunchStatusSeverity;
				return false;
			}
		}
		else if (f_NeedsEncryption())
		{
			o_bNeedsEncryption = true;
			if (!f_EncryptionOpened() && m_pThis->mp_KeyManagerSubscription.m_Actors.f_IsEmpty())
			{
				o_State = "Waiting for key manager to become available";
				o_Severity = CAppManagerInterface::EStatusSeverity_Warning;
				return false;
			}
		}

		for (auto &Dependency : m_Settings.m_Dependencies)
		{
			auto pDependencyApplication = m_pThis->mp_Applications.f_FindEqual(Dependency);
			if (!pDependencyApplication)
			{
				o_State = fg_Format("Dependent application '{}' does not exists", Dependency);
				o_Severity = CAppManagerInterface::EStatusSeverity_Error;
				return false;
			}
			if ((*pDependencyApplication)->m_LaunchStatusSeverity != CAppManagerInterface::EStatusSeverity_None)
			{
				o_State = fg_Format("Dependent application '{}' not yet launched: {}", Dependency, (*pDependencyApplication)->m_LaunchStatus);
				o_Severity = (*pDependencyApplication)->m_LaunchStatusSeverity;
				return false;
			}
		}

		return true;
	}

	bool CAppManagerActor::fp_AutoStartApp(TCSharedPointer<CApplication> const &_pApplication, bool &o_bNeedsEncryption)
	{
		auto &Application = *_pApplication;

		CStr Status;
		CAppManagerInterface::EStatusSeverity Severity;
		bool bDependenciesSatisfied = Application.f_DependenciesSatisfied(Status, Severity, o_bNeedsEncryption);

		// An operation on the child of a removed parent, or its stop, can be stuck and must not keep the initial startup from finishing. When
		// the parent is added again before the other applications have started, the startup waits for the child again.
		if (Application.f_IsInProgress())
			return Application.f_IsParentRemoved();

		// Wait for a pending stop before launching so it cannot kill the new process. After a failed stop, wait for a successful stop while
		// a launcher or environment can still reach the process. Initial startup treats a completed failed stop as settled.
		bool bStopIncomplete = Application.m_bStopIncomplete && (Application.m_pLaunchedEnvironment || !Application.m_ProcessLaunch.f_IsOfType<void>());
		if (Application.m_bPendingStop || bStopIncomplete)
		{
			Application.m_bAutoLaunchWaitsForStop = true;
			return !Application.m_bPendingStop || Application.f_IsParentRemoved();
		}

		// Wait for an environment retry when the application is eligible to launch. A manual stop or a failed update can block launch, and
		// a pending settings restart can supply a later dependency check.
		bool bWaitsForEnvironmentRetry = false;
		bool bWaitsForSettingsRestart = false;
		if
		(
			!Application.m_Settings.m_LaunchEnvironment.f_IsEmpty()
			&& !Application.m_Settings.m_Executable.f_IsEmpty()
			&& !Application.m_Settings.m_bSelfUpdateSource
			&& !Application.m_bPreventLaunch_User
			&& !Application.m_bPreventLaunch_Update
		)
		{
			auto *pEnvironment = mp_pEnvironmentManager->m_Environments.f_FindEqual(Application.m_Settings.m_LaunchEnvironment);
			if (pEnvironment && (*pEnvironment)->m_nAutoStartDelays && !(*pEnvironment)->f_IsStarted() && !(*pEnvironment)->m_bStarting && !(*pEnvironment)->m_bStoppedManually)
				bWaitsForEnvironmentRetry = true;

			if
			(
				pEnvironment
				&& mp_pEnvironmentManager->f_EnvironmentWaitsForSettingsRestart(*pEnvironment)
				&& ((*pEnvironment)->m_bStopping || !(*pEnvironment)->f_IsStarted())
				&& !(*pEnvironment)->m_bStarting
				&& !(*pEnvironment)->m_bStoppedManually
			)
			{
				bWaitsForSettingsRestart = true;
			}
		}

		if (!bDependenciesSatisfied)
		{
			if (!Application.f_IsLaunched() || Application.m_bStopped)
			{
				// Don't recursively call update application dependencies
				fp_SetAppLaunchStatus(_pApplication, Status, Severity);
				return !bWaitsForEnvironmentRetry && !bWaitsForSettingsRestart;
			}

			if (Application.m_Settings.m_bStopOnDependencyFailure)
			{
				Application.f_Stop(EStopFlag_AutoStart) > [this, _pApplication, Status, Severity](TCAsyncResult<uint32> &&_Result)
					{
						auto &Application = *_pApplication;
						if (!_Result)
							DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "App '{}' failed to stop (when dependency failed): {}", Application.m_Name, _Result.f_GetExceptionStr());

						if (!Application.m_bStopped)
							return;

						if (_Result)
							fp_SetAppLaunchStatus(_pApplication, "Stopped because dependency failed: {}"_f << Status, Severity);
						else
							fp_SetAppLaunchStatus(_pApplication, "Failed to stop (when dependency failed): {}"_f << _Result.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);
					}
				;

				return !Application.m_bPendingStop;
			}
			return true;
		}

		if (Application.f_IsLaunched())
			return true;

		// An agent can report a relaunch while the host still waits for the application's dependents and children to stop.
		bool bDependencyStopping = Application.m_pParentApplication && Application.m_pParentApplication->m_bPendingStop;
		for (auto &Dependency : Application.m_Settings.m_Dependencies)
		{
			auto *pDependency = mp_Applications.f_FindEqual(Dependency);
			bDependencyStopping = bDependencyStopping || (pDependency && (*pDependency)->m_bPendingStop);
		}

		if (bDependencyStopping)
		{
			fp_SetAppLaunchStatus(_pApplication, "Waiting for a dependency to finish stopping", CAppManagerInterface::EStatusSeverity_Warning);
			return true;
		}

		// A failure delays automatic retries to avoid a launch loop. Explicit starts can try again before the delay ends.
		if (!Application.m_Settings.m_LaunchEnvironment.f_IsEmpty() && !Application.m_Settings.m_Executable.f_IsEmpty() && !Application.m_Settings.m_bSelfUpdateSource)
		{
			auto *pEnvironment = mp_pEnvironmentManager->m_Environments.f_FindEqual(Application.m_Settings.m_LaunchEnvironment);

			// Let the settings batch restore this environment. A competing start can apply VM settings before the remaining stops finish.
			if (pEnvironment && mp_pEnvironmentManager->f_EnvironmentWaitsForSettingsRestart(*pEnvironment) && !(*pEnvironment)->f_IsStarted() && !(*pEnvironment)->m_bStarting)
			{
				fp_SetAppLaunchStatus
					(
						_pApplication
						, "Waiting for the settings restart of environment '{}'"_f << Application.m_Settings.m_LaunchEnvironment
						, CAppManagerInterface::EStatusSeverity_Warning
					)
				;
				return Application.m_bPreventLaunch_User || Application.m_bPreventLaunch_Update;
			}

			if (bWaitsForEnvironmentRetry)
			{
				fp_SetAppLaunchStatus
					(
						_pApplication
						, "Waiting to retry starting environment '{}'"_f << Application.m_Settings.m_LaunchEnvironment
						, CAppManagerInterface::EStatusSeverity_Error
					)
				;
				return false;
			}
		}

		++mp_PendingAutoLaunches;
		++Application.m_nPendingAutoLaunches;
		auto CleanupAutoLaunches = g_OnScopeExitActor / [this, _pApplication]
			{
				// A removal already ended the count
				if (!_pApplication->m_nPendingAutoLaunches)
					return;

				--_pApplication->m_nPendingAutoLaunches;
				if (--mp_PendingAutoLaunches == 0)
					fp_UpdateApplicationDependencies();
			}
		;

		auto InProgressScope = Application.f_SetInProgress("AutoStartApp");
		umint nDependencyRemovals = Application.m_nDependencyRemovals;
		fp_LaunchApp(_pApplication, true) > [this, InProgressScope = fg_Move(InProgressScope), _pApplication, CleanupAutoLaunches, nDependencyRemovals]
			(TCAsyncResult<CAppLaunchResult> &&_Result)
			{
				if (_Result)
					return;

				// The parent, or an application this one depends on, can already have been added again
				if (_pApplication->f_IsRemoving() || _pApplication->m_nDependencyRemovals != nDependencyRemovals)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "The launch of app '{}' ended because of a removal: {}", _pApplication->m_Name, _Result.f_GetExceptionStr());
					return;
				}

				fp_InitialStartupFailed(_Result.f_GetException());

				auto &Application = *_pApplication;

				// Delay retries after synchronous launch failures so dependency processing cannot retry indefinitely without suspending.
				if (!Application.m_bStopped && !Application.m_bDeleted && !Application.m_bPreventLaunch_DelayAfterFailure && !Application.f_IsLaunched())
					fp_ScheduleRelaunchApp(_pApplication);

				if (Application.m_LaunchStatus.f_IsEmpty())
					fp_AppLaunchStateChanged(_pApplication, fg_Format("Failed launch: {}", _Result.f_GetExceptionStr()), CAppManagerInterface::EStatusSeverity_Error);

				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "App '{}' failed launch: {}", Application.m_Name, _Result.f_GetExceptionStr());
			}
		;

		return true;
	}

	void CAppManagerActor::fp_UpdateApplicationDependencies()
	{
		bool bAllStarted = true;
		bool bNeedEncryption = false;

		for (auto &pApplication : mp_Applications)
		{
			auto &Application = *pApplication;

			if (Application.m_bAgentRestartPending && !Application.f_IsRemoving() && !(Application.m_pParentApplication && Application.m_pParentApplication->f_IsInProgress()))
			{
				Application.m_bAgentRestartPending = false;
				mp_pEnvironmentManager->f_RestartEnvironmentsForAgentApplication(Application.m_Name);
			}

			if (Application.m_bStopped && !Application.m_bAutoStart)
				continue;

			if (!fp_AutoStartApp(pApplication, bNeedEncryption))
				bAllStarted = false;
		}

		fp_UpdateEncryptionSensorStatus(bNeedEncryption) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to report encryption sensor status");

		if (bAllStarted && mp_PendingAutoLaunches == 0)
		{
			if (!mp_InitialStartupResult.f_IsSet())
				mp_InitialStartupResult.f_SetResult();
		}

		if (mp_bPendingAutoUpdate)
			fp_AutoUpdate_Update(false);

		mp_pEnvironmentManager->f_AutoStartEnvironments();
	}

	TCFuture<void> CAppManagerActor::fp_UpdateEncryptionSensorStatus(bool _bNeedEncryption)
	{
		if (!mp_bEnableEncryptionStatusSensors)
			co_return {};

		if (!_bNeedEncryption)
		{
			if (!!mp_EncryptionSensorReporter.m_fReportReadings)
			{
				auto SequenceSubscription = co_await mp_EncryptionSensorReporterSequencer.f_Sequence();

				if (!!mp_EncryptionSensorReporter.m_fReportReadings)
				{
					CDistributedAppSensorReporter::CStatus NewStatus
						{
							.m_Severity = CDistributedAppSensorReporter::EStatusSeverity_Ok
							, .m_Description = "Encryption not needed"
						}
					;
					mp_LastEncryptionReporterSensorStatus = NewStatus;

					TCVector<CDistributedAppSensorReporter::CSensorReading> Readings;
					Readings.f_Insert().m_Data = fg_Move(NewStatus);

					co_await mp_EncryptionSensorReporter.m_fReportReadings(fg_Move(Readings)).f_Wrap()
						> fg_LogError("Malterlib/Cloud/AppManager", "Failed to clear encryption sensor status")
					;

					co_await fg_Move(mp_EncryptionSensorReporter.m_fReportReadings).f_Destroy();
				}
			}

			co_return {};
		}

		auto CheckDestroy = co_await f_CheckDestroyedOnResume();

		if (!mp_EncryptionSensorReporter.m_fReportReadings)
		{
			auto SequenceSubscription = co_await mp_EncryptionSensorReporterSequencer.f_Sequence();
			if (!mp_EncryptionSensorReporter.m_fReportReadings)
			{
				CDistributedAppSensorReporter::CSensorInfo SensorInfo;
				SensorInfo.m_Identifier = "org.malterlib.appmanager.encryption.status";
				SensorInfo.m_Name = "Encryption Status";
				SensorInfo.m_Type = NConcurrency::CDistributedAppSensorReporter::ESensorDataType_Status;

				mp_EncryptionSensorReporter = co_await fp_OpenSensorReporter(fg_Move(SensorInfo));
			}
		}

		if (!mp_EncryptionSensorReporter.m_fReportReadings)
			co_return {};

		CDistributedAppSensorReporter::CStatus NewStatus;

		if (mp_KeyManagerSubscription.m_Actors.f_IsEmpty())
		{
			NewStatus.m_Description = "No key manager available";
			NewStatus.m_Severity = CDistributedAppSensorReporter::EStatusSeverity_Error;
		}
		else
		{
			NewStatus.m_Description = "Key manager is available";
			NewStatus.m_Severity = CDistributedAppSensorReporter::EStatusSeverity_Ok;
		}

		if (mp_LastEncryptionReporterSensorStatus && NewStatus == *mp_LastEncryptionReporterSensorStatus)
			co_return {};

		mp_LastEncryptionReporterSensorStatus = NewStatus;

		TCVector<CDistributedAppSensorReporter::CSensorReading> Readings;
		Readings.f_Insert().m_Data = fg_Move(NewStatus);

		co_await mp_EncryptionSensorReporter.m_fReportReadings(fg_Move(Readings));

		co_return {};
	}
}
