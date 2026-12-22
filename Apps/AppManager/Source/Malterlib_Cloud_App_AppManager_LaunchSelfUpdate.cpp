// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::fp_LaunchSelfUpdateSource(TCSharedPointer<CApplication> _pApplication) -> TCFuture<CAppLaunchResult>
	{
		CAppLaunchResult Result;

		if (!_pApplication->m_bJustUpdated)
		{
			fp_AppLaunchStateChanged(_pApplication, "Ready", CAppManagerInterface::EStatusSeverity_None);
			_pApplication->m_bLaunched = true;

			co_return fg_Move(Result);
		}

		if (mp_State.m_bStoppingApp || mp_Shutdown.f_RefusesLaunches())
			co_return DMibErrorInstance("The AppManager is shutting down. The self update runs when it starts again.");

		co_await fp_LaunchSelfUpdateSource_DropReplacedUpdate(_pApplication);

		if (_pApplication->m_bDeleted)
			co_return DMibErrorInstance("The self update source was removed before its self update ran");

		// Clear the pending launch flag before handing over the new build so the replacement cannot repeat it. Recheck shutdown and
		// application state after saving.
		_pApplication->m_bJustUpdated = false;

		// Move the deferred attempt to the pending record. Startup or the current process can report it, depending on whether AppManager restarts.
		fp_MoveSelfUpdateRecord(_pApplication->m_Name, "DeferredSelfUpdateProcess", "PendingSelfUpdateProcess");
		co_await (fp_UpdateApplicationJson(_pApplication) % "Failed to save the state of the self update source");

		if (_pApplication->m_bDeleted)
		{
			auto &StateData = mp_State.m_StateDatabase.m_Data;
			if (auto *pRecord = StateData.f_GetMember("PendingSelfUpdateProcess", EJsonType_Object))
			{
				if (pRecord->f_GetMemberValue("Name", "").f_String() == _pApplication->m_Name)
				{
					StateData.f_RemoveMember("PendingSelfUpdateProcess");
					co_await (fp_SaveStateDatabase() % "Failed to remove the record of the self update of the removed source");
				}
			}

			co_return DMibErrorInstance("The self update source was removed before its self update ran");
		}

		if (mp_State.m_bStoppingApp || mp_Shutdown.f_RefusesLaunches() || _pApplication->m_bStopped)
		{
			_pApplication->m_bJustUpdated = true;
			fp_MoveSelfUpdateRecord(_pApplication->m_Name, "PendingSelfUpdateProcess", "DeferredSelfUpdateProcess");
			co_await (fp_UpdateApplicationJson(_pApplication) % "Failed to save the state of the self update source");
			if (mp_State.m_bStoppingApp || mp_Shutdown.f_RefusesLaunches())
				co_return DMibErrorInstance("The AppManager is shutting down. The self update runs when it starts again.");

			co_return DMibErrorInstance("The self update source was stopped. The self update runs when it is started again.");
		}

		fp_AppLaunchStateChanged(_pApplication, "Self update source - running self update", CAppManagerInterface::EStatusSeverity_Warning);
		auto SelfUpdateResult = co_await fp_SelfUpdate(_pApplication).f_Wrap();
		if (!SelfUpdateResult || !*SelfUpdateResult)
			co_await fp_LaunchSelfUpdateSource_ReportWithoutRestart(_pApplication);

		if (!SelfUpdateResult)
			co_return SelfUpdateResult.f_GetException();

		Result.m_bQuitManager = *SelfUpdateResult;
		if (Result.m_bQuitManager)
			fp_AppLaunchStateChanged(_pApplication, "Self update source - restarting self", CAppManagerInterface::EStatusSeverity_Warning);
		else
			fp_AppLaunchStateChanged(_pApplication, "Ready", CAppManagerInterface::EStatusSeverity_None);

		_pApplication->m_bLaunched = true;

		co_return fg_Move(Result);
	}

	void CAppManagerActor::fp_MoveSelfUpdateRecord(CStr const &_Name, CStr const &_From, CStr const &_To)
	{
		auto &StateData = mp_State.m_StateDatabase.m_Data;
		auto *pRecord = StateData.f_GetMember(_From, EJsonType_Object);
		if (!pRecord || pRecord->f_GetMemberValue("Name", "").f_String() != _Name)
			return;

		auto Record = fg_Move(*pRecord);
		StateData.f_RemoveMember(_From);
		StateData[_To] = fg_Move(Record);
	}

	// A deferred result belongs to one installed build. Drop it if another build now occupies the source application.
	TCFuture<void> CAppManagerActor::fp_LaunchSelfUpdateSource_DropReplacedUpdate(TCSharedPointer<CApplication> _pApplication)
	{
		auto *pDeferredRecord = mp_State.m_StateDatabase.m_Data.f_GetMember("DeferredSelfUpdateProcess", EJsonType_Object);
		if (pDeferredRecord && pDeferredRecord->f_GetMemberValue("Name", "").f_String() == _pApplication->m_Name)
		{
			CPendingSelfupdate Deferred;
			{
				auto CaptureScope = co_await (g_CaptureExceptions % "Failed to read the record of the deferred self update");
				Deferred = fsp_PendingSelfUpdateFromRecord(*pDeferredRecord);
			}

			if
			(
				Deferred.m_VersionID != _pApplication->m_LastInstalledVersion
				|| Deferred.m_VersionTime != _pApplication->m_LastInstalledVersionInfo.m_Time
				|| Deferred.m_VersionRetrySequence != _pApplication->m_LastInstalledVersionInfo.m_RetrySequence
			)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Warning
						, "Dropping the deferred self update of '{}' to {}, since {} was installed after it"
						, _pApplication->m_Name
						, Deferred.m_VersionID
						, _pApplication->m_LastInstalledVersion
					)
				;
				mp_State.m_StateDatabase.m_Data.f_RemoveMember("DeferredSelfUpdateProcess");
			}
		}

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_LaunchSelfUpdateSource_ReportWithoutRestart(TCSharedPointer<CApplication> _pApplication)
	{
		if (auto *pRecord = mp_State.m_StateDatabase.m_Data.f_GetMember("PendingSelfUpdateProcess", EJsonType_Object))
		{
			CPendingSelfupdate PendingSelfUpdate;
			{
				auto CaptureScope = co_await (g_CaptureExceptions % "Failed to read the record of the deferred self update");
				PendingSelfUpdate = fsp_PendingSelfUpdateFromRecord(*pRecord);
			}

			mp_State.m_StateDatabase.m_Data.f_RemoveMember("PendingSelfUpdateProcess");

			if (mp_InitialStartupResultFuture.f_IsValid() && !mp_InitialStartupResult.f_IsSet())
				fp_StartPendingSelfUpdateReporting(PendingSelfUpdate);
			else
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Warning
						, "Not recording the result of the deferred self update of '{}', since the startup of the AppManager ended or reports another one"
						, _pApplication->m_Name
					)
				;
			}

			co_await fp_SaveStateDatabase().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to remove the record of the deferred self update");
		}

		co_return {};
	}
}
