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

	// Whether the next launch of this application opens its encryption: a root application with encrypted storage that isn't closing and isn't
	// prevented from launching.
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

	bool CAppManagerActor::CApplication::f_DependenciesSatisfied(CStr &o_State, CAppManagerInterface::EStatusSeverity &o_Severity, bool &o_bNeedsEncryption) const
	{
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
			auto *pEnvironment = m_pThis->mp_Environments.f_FindEqual(m_Settings.m_LaunchEnvironment);
			if (pEnvironment && (*pEnvironment)->m_bStoppedManually)
			{
				o_State = fg_Format("Environment '{}' was stopped. Start it with --environment-start.", m_Settings.m_LaunchEnvironment);
				o_Severity = CAppManagerInterface::EStatusSeverity_Warning;
				return false;
			}

			// The launch of an application without an executable doesn't start the environment, so it doesn't wait for what a start needs. An
			// application that opens the storage of the environment can depend on such a package in it.
			bool bLaunchStartsEnvironment = !m_Settings.m_Executable.f_IsEmpty() && !m_Settings.m_bSelfUpdateSource;

			// The environment cannot start until its storage and mounts are available. Opening an encryption updates the dependencies. A started
			// environment already has its mounts: changed mounts apply at its next start, which checks them again. Its storage is checked also
			// while it runs, so no launch begins while the encryption of its parent closes.
			CStr StorageError;
			CAppManagerInterface::EStatusSeverity StorageSeverity;

			// The launch of a root application opens its encryption before it starts the environment, and nothing else opens it after a restart,
			// so the launch must not wait for storage or mounts under that encryption. A closing encryption must finish closing first. Storage
			// under the encryption of another root application waits for that application's launch, so two root applications that each launch
			// in an environment stored under the other's encryption never launch; administrators don't configure such a cycle.
			bool bLaunchOpensEncryption = f_LaunchOpensEncryption();
			bool bLaunchOpensStorage = false;
			if (pEnvironment && bLaunchOpensEncryption)
			{
				auto pEnvironmentParent = m_pThis->fp_GetEnvironmentParentApplication(**pEnvironment);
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
					(!bLaunchOpensStorage && !m_pThis->fp_EnvironmentStorageReady(**pEnvironment, StorageError, StorageSeverity))
					|| (!(*pEnvironment)->f_IsStarted() && !m_pThis->fp_EnvironmentMountsReady(**pEnvironment, StorageError, StorageSeverity, bLaunchOpensEncryption ? this : nullptr))
				)
			)
			{
				o_State = fg_Format("Waiting for the storage of environment '{}': {}", m_Settings.m_LaunchEnvironment, StorageError);
				o_Severity = StorageSeverity;
				return false;
			}

			// A launch during a stop could bring the environment back after the stop completes. A launch during removal cannot succeed.
			if (pEnvironment && ((*pEnvironment)->m_bStopping || (*pEnvironment)->m_bRemoving))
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

		if (Application.f_IsInProgress())
			return false;

		// A launch while the application stops can reach its process before the stop does, and the stop then ends the launched process. A stop that
		// failed while its launcher or the agent of its environment can still reach the process leaves the launch to the next stop that completes,
		// which updates the dependencies, so a process that survived the stop isn't taken as launched. A process that can't be reached any more
		// ended with its launcher or its environment, so the launch doesn't wait for a stop that nothing would run. The initial startup waits only
		// for a stop in progress: the status of a stop that failed is the result of the application, as an administrator's stop completes it.
		bool bStopIncomplete = Application.m_bStopIncomplete && (Application.m_pLaunchedEnvironment || !Application.m_ProcessLaunch.f_IsOfType<void>());
		if (Application.m_bPendingStop || bStopIncomplete)
		{
			Application.m_bAutoLaunchWaitsForStop = true;
			return !Application.m_bPendingStop;
		}

		// The environment of the application waits for the delay after a failed start or an unexpected stop. The launch that the end of the delay
		// retries reports the result of the initial startup, so the application doesn't count as started meanwhile, also while the environment
		// is torn down. An application that an administrator stopped or a failed update blocked doesn't launch when the environment recovers, so
		// it doesn't wait for the retry, nor one whose environment was stopped with --environment-stop, as that stop prevents the retry.
		// The same goes, with the same exceptions, for the settings restart of a batch that reserved the environment, also while the batch stops it:
		// the application launches when the batch updates the dependencies after its starts, and the batch doesn't start an environment that was
		// stopped with --environment-stop.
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
			auto *pEnvironment = mp_Environments.f_FindEqual(Application.m_Settings.m_LaunchEnvironment);
			if (pEnvironment && (*pEnvironment)->m_nAutoStartDelays && !(*pEnvironment)->f_IsStarted() && !(*pEnvironment)->m_bStarting && !(*pEnvironment)->m_bStoppedManually)
				bWaitsForEnvironmentRetry = true;

			if
			(
				pEnvironment
				&& fp_EnvironmentWaitsForSettingsRestart(*pEnvironment)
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

						// The end of the stop can launch the application again when its dependencies recovered meanwhile, also the end of a stop that
						// failed before it reached a process, and that launch reports its own status
						if (!Application.m_bStopped)
							return;

						if (_Result)
							fp_SetAppLaunchStatus(_pApplication, "Stopped because dependency failed: {}"_f << Status, Severity);
						else
							fp_SetAppLaunchStatus(_pApplication, "Failed to stop (when dependency failed): {}"_f << _Result.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);
					}
				;
			}
			return true;
		}

		if (Application.f_IsLaunched())
			return true;

		// After a failed start, automatic launches start the environment again only after a delay, as relaunches of applications are. Explicit
		// launches, like --application-start and --environment-start, start it at once, and the end of the delay updates the dependencies. The
		// delay is checked as the launch begins: a launch already on its way when another start fails can still start the environment, since
		// the delay bounds repeated failing starts, which one launch in flight doesn't repeat.
		if (!Application.m_Settings.m_LaunchEnvironment.f_IsEmpty() && !Application.m_Settings.m_Executable.f_IsEmpty() && !Application.m_Settings.m_bSelfUpdateSource)
		{
			auto *pEnvironment = mp_Environments.f_FindEqual(Application.m_Settings.m_LaunchEnvironment);

			// A settings batch that stopped the environment starts it once it stopped the others, since a start before applies the new settings of
			// the shared VM while the batch still stops environments. The application launches when the batch updates the dependencies after
			// its starts, so the initial startup waits for it, unless an administrator's stop or a failed update blocks its launch.
			if (pEnvironment && fp_EnvironmentWaitsForSettingsRestart(*pEnvironment) && !(*pEnvironment)->f_IsStarted() && !(*pEnvironment)->m_bStarting)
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
		auto CleanupAutoLaunches = g_OnScopeExitActor / [this]
			{
				if (--mp_PendingAutoLaunches == 0)
					fp_UpdateApplicationDependencies();
			}
		;

		auto InProgressScope = Application.f_SetInProgress("AutoStartApp");
		fp_LaunchApp(_pApplication, true) > [this, InProgressScope = fg_Move(InProgressScope), _pApplication, CleanupAutoLaunches](TCAsyncResult<CAppLaunchResult> &&_Result)
			{
				if (_Result)
					return;

				fp_InitialStartupFailed(_Result.f_GetException());

				auto &Application = *_pApplication;

				// A synchronous launch failure must arrange a delayed retry, or dependency handling can retry it repeatedly without suspending.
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
			fp_AutoUpdate_Update();

		fp_AutoStartEnvironments();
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
