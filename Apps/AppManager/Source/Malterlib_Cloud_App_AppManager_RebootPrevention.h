// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

namespace NMib::NCloud::NAppManager
{
	struct CAppManagerActor::CRebootPreventionTracker : public CActorInternal
	{
		struct CCheckParams
		{
			bool m_bErrorOnPreventReboot = false;
			bool m_bCriticalLog = false;
			bool m_bIgnoreGuestDeferrals = false;
		};

		enum class EPreventedReboot : uint32
		{
			mc_None
			, mc_GuestDeferrals /// Only bounded deferrals from container and VM guests remain.
			, mc_Host
		};

		CRebootPreventionTracker(CAppManagerActor *_pThis);

		TCFuture<void> f_WatchInitialSensors();
		TCFuture<void> f_WatchSensor(TCSharedPointer<CApplication> _pApplication, CDistributedAppSensorReporter::CSensorInfo _SensorInfo);
		TCFuture<void> f_RemoveApplication(CStr _Application);
		void f_UpdateApplicationFlags(CStr const &_Application);
		bool f_ApplicationPreventsReboot(CApplication const &_Application, fp64 _Now);
		TCFuture<EPreventedReboot> f_CheckAndLog(CCheckParams _Params);
		TCFuture<void> f_Destroy();

	private:
		struct CWatch
		{
			CStr m_Application;
			CDistributedAppSensorReporter::CSensorInfo m_SensorInfo;
			CActorSubscription m_SensorSubscription;
			TCOptional<CDistributedAppSensorReader_SensorKeyAndReading> m_LastReading;
			CDistributedAppSensorReporter::ESensorInfoFlag m_PreventedFlags = CDistributedAppSensorReporter::ESensorInfoFlag::mc_None;
		};

		struct CCounts
		{
			umint m_nPreventRebootOnWarning = 0;
			umint m_nPreventRebootOnError = 0;
			umint m_nPreventRebootOnOutdated = 0;
		};

		static void fsp_SetApplicationFlags(CApplication &_Application, CDistributedAppSensorReporter::ESensorInfoFlag _Prevented);

		TCFuture<void> fp_UpdateApplications();
		void fp_UpdateWatchFlags(CDistributedAppSensorReporter::CSensorInfoKey const &_Key, CWatch &_Watch, NTime::CTime const &_Now);
		void fp_SetWatchFlags(CDistributedAppSensorReporter::CSensorInfoKey const &_Key, CWatch &_Watch, CDistributedAppSensorReporter::ESensorInfoFlag _Prevented);
		void fp_RemoveWatch(CDistributedAppSensorReporter::CSensorInfoKey const &_Key);

		CAppManagerActor *mp_pThis;
		TCMap<CDistributedAppSensorReporter::CSensorInfoKey, CWatch> mp_Watches;
		TCMap<CStr, TCSet<CDistributedAppSensorReporter::CSensorInfoKey>> mp_WatchesByApplication;
		TCMap<CStr, TCMap<CStr, CCounts>> mp_Counts;
		CSequencer mp_WatchSequencer{"AppManagerActor RebootPreventionWatchSequencer"};
		CActorSubscription mp_TimerSubscription;
		CStr mp_LastDescription;
	};
}
