// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/LogError>

namespace NMib::NCloud::NAppManager
{
	namespace
	{
		CHostMonitorRebootSchedule fg_ParseRebootSchedule(NEncoding::CEJsonSorted const &_AutoUpdateConfig)
		{
			CEJsonSorted DefaultSchedule =
				{
					"Hour"_= 0
					, "Minute"_= 0
				}
			;
			auto RebootScheduleJson = _AutoUpdateConfig.f_GetMemberValue("RebootSchedule", DefaultSchedule).f_Object(); // Default to midnight every day

			CHostMonitorRebootSchedule RebootSchedule;

			if (auto *pValue = RebootScheduleJson.f_GetMember("Month", EJsonType_Integer))
				RebootSchedule.m_Month = fg_Clamp(pValue->f_Integer(), 1, 12);

			if (auto *pValue = RebootScheduleJson.f_GetMember("DayOfMonth", EJsonType_Integer))
			{
				if (RebootSchedule.m_Month)
				{
					auto AllowedDaysInMonth = CTimeConvert::fs_GetDaysInMonth(*RebootSchedule.m_Month - 1);
					if (*RebootSchedule.m_Month == 2)
						AllowedDaysInMonth = 29;

					RebootSchedule.m_DayOfMonth = fg_Clamp(pValue->f_Integer(), 1, AllowedDaysInMonth);
				}
				else
					RebootSchedule.m_DayOfMonth = fg_Clamp(pValue->f_Integer(), 1, 31);
			}
			else if (auto *pValue = RebootScheduleJson.f_GetMember("DayOfWeek", EJsonType_Integer))
				RebootSchedule.m_DayOfWeek = fg_Clamp(pValue->f_Integer(), 0, 6);

			if (auto *pValue = RebootScheduleJson.f_GetMember("Hour", EJsonType_Integer))
				RebootSchedule.m_Hour = fg_Clamp(pValue->f_Integer(), 0, 23);

			if (auto *pValue = RebootScheduleJson.f_GetMember("Minute", EJsonType_Integer))
				RebootSchedule.m_Minute = fg_Clamp(pValue->f_Integer(), 0, 59);

			return RebootSchedule;
		}
	}

	NConcurrency::TCActorFunctor<NConcurrency::TCFuture<void> ()> CAppManagerActor::CHostMonitorController::fp_RebootNeededFunctor(CEJsonSorted const &_AutoUpdateConfig)
	{
		return g_ActorFunctor / [this, Schedule = fg_ParseRebootSchedule(_AutoUpdateConfig), Generation = mp_Generation]() -> TCFuture<void>
			{
				co_return co_await fp_OnRebootNeeded(Schedule, Generation);
			}
		;
	}

	TCFuture<void> CAppManagerActor::CHostMonitorController::fp_OnRebootNeeded(CHostMonitorRebootSchedule _Schedule, umint _Generation)
	{
		if (mp_bRebootScheduled || _Generation != mp_Generation || mp_pThis->mp_State.m_bStoppingApp)
			co_return {};

		mp_bRebootScheduled = true;

		auto EarliestRebootTime = CTime::fs_NowUTC();

		if (auto *pValue = mp_pThis->mp_State.m_StateDatabase.m_Data.f_GetMember("LastHostMonitorReboot", EEJsonType_Date))
		{
			if ((EarliestRebootTime - pValue->f_Date()).f_GetSecondsFraction() < 24_hours)
				EarliestRebootTime += CTimeSpanConvert::fs_CreateHourSpan(24);
		}

		auto RebootTime = _Schedule.f_GetNextRebootTime(EarliestRebootTime);

		fp64 RebootInSeconds = (RebootTime - CTime::fs_NowUTC()).f_GetSecondsFraction();

		if (RebootInSeconds >= 0.001)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Automatic restart scheduled for {tc5}", RebootTime);

			auto TimeoutAbortable = co_await fg_TimeoutAbortable(RebootInSeconds);

			// Abort a timer that became obsolete while it was being registered, including when replacement or shutdown cannot find it to
			// cancel.
			if (_Generation != mp_Generation || mp_pThis->mp_State.m_bStoppingApp)
				co_await TimeoutAbortable.m_Subscription->f_Destroy();
			else
				mp_RebootTimerSubscription = fg_Move(TimeoutAbortable.m_Subscription);

			co_await fg_Move(TimeoutAbortable.m_Future);
		}
		else
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Requesting an automatic restart now");

		// Prevent an old monitor's restart request from clearing the scheduled flag owned by the new monitor.
		auto OnResume = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					if (_Generation != mp_Generation)
						return DMibErrorInstance("The host monitor was replaced");

					return {};
				}
			)
		;

		if (mp_pThis->mp_pEnvironmentAgent)
		{
			mp_pThis->mp_State.m_StateDatabase.m_Data["PendingHostMonitorReboot"] = CTime::fs_NowUTC();
			if (auto SaveResult = co_await mp_pThis->mp_State.m_StateDatabase.f_Save().f_Wrap(); !SaveResult)
			{
				mp_bRebootScheduled = false;

				co_return DMibErrorInstance("Failed to save state database: {}"_f << SaveResult.f_GetExceptionStr());
			}

			auto Result = co_await mp_pThis->mp_pEnvironmentAgent->f_RequestRestart().f_Wrap();

			mp_bRebootScheduled = false;

			if (!Result)
				co_return Result.f_GetException();
		}
		else
		{
			mp_pThis->mp_State.m_StateDatabase.m_Data["LastHostMonitorReboot"] = CTime::fs_NowUTC();
			co_await (mp_pThis->mp_State.m_StateDatabase.f_Save() % "Failed to save state database");

			co_await mp_pThis->fp_Reboot(false);
		}

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CHostMonitorController::f_CancelScheduledReboot()
	{
		if (mp_RebootTimerSubscription)
			co_await fg_Exchange(mp_RebootTimerSubscription, nullptr)->f_Destroy().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to cancel the automatic restart timer");

		co_return {};
	}

	// Use the saved request time in the loop guard when the agent next starts. The request itself does not prove a restart occurred.
	TCFuture<void> CAppManagerActor::CHostMonitorController::f_CountRequestedEnvironmentRestart()
	{
		auto &StateDatabase = mp_pThis->mp_State.m_StateDatabase;

		auto *pPending = StateDatabase.m_Data.f_GetMember("PendingHostMonitorReboot", EEJsonType_Date);
		if (!pPending)
			co_return {};

		CTime PendingTime = pPending->f_Date();
		StateDatabase.m_Data["LastHostMonitorReboot"] = PendingTime;
		StateDatabase.m_Data.f_RemoveMember("PendingHostMonitorReboot");
		co_await StateDatabase.f_Save().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to save the previous restart request time at agent startup");

		co_return {};
	}
}
