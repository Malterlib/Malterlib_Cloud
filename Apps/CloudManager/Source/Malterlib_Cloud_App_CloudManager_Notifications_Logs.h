// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

namespace NMib::NCloud::NCloudManager
{
	struct CCloudManagerServer;

	struct CLogNotifications : public CAllowUnsafeThis
	{
		CLogNotifications(DMibOwnActor CCloudManagerServer &_This);

		TCFuture<void> f_Init();
		TCFuture<void> f_Destroy();

	private:
		struct CLogStatus
		{
			CDistributedAppLogReporter::CLogInfo const *f_GetInfo();

			CDistributedAppLogReporter::CLogInfo m_Info;
			bool m_bInfoValid = false;
		};

		struct CAlertConfig
		{
			CDistributedAppLogReader_LogEntrySubscriptionFilter m_Filter;
			TCOptional<CSlackActor::EPredefinedColor> m_SlackColor;
			TCOptional<CNotifications::EType> m_TypeFlags = CNotifications::EType_None;
			CStr m_Message = "```{}```";

			TCVector<CDistributedAppLogReader_LogKeyAndEntry> m_QueuedEntries;
		};

		void fp_ScheduleSlackNotification();
		TCFuture<void> fp_SendSlackNotifications();

		DMibOwnActor CCloudManagerServer &mp_This;

		TCVector<CAlertConfig> mp_AlertConfigs;

		CActorSubscription mp_LogSubscription;
		CActorSubscription mp_LogEntriesSubscription;

		CSequencer mp_UpdateSequencer{"LogNotifications UpdateSequencer"};

		TCMap<CDistributedAppLogReporter::CLogInfoKey, CLogStatus> mp_LogStatuses;

		NTime::CTime mp_LastSeenTimestamp;

		bool mp_bSubscribedToLogs = false;
		bool mp_bSendingSlackNotifications = false;
		bool mp_bRescheduleSlackNotifications = false;
		bool mp_bSlackNotificationsScheduled = false;
	};
}
