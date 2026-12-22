// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

namespace NMib::NCloud::NAppManager
{
	struct CAppManagerActor::CUpdateNotifier : public CActorInternal
	{
		CUpdateNotifier(CAppManagerActor *_pThis);

		auto f_Subscribe(CAppManagerInterface::CSubscribeUpdateNotifications &&_Params, CCallingHostInfo const &_CallingHostInfo, CDistributedAppAuditor const &_Auditor)
			-> NConcurrency::TCActorSubscriptionWithID<>
		;
		TCFuture<void> f_Send(CAppManagerInterface::CUpdateNotification _Notification);
		TCFuture<void> f_DestroySubscriptions();
		void f_DestroySequencer();

		fp64 m_Timeout = mc_DefaultUpdateNotificationTimeout;

	private:
		struct CSubscription
		{
			TCActorFunctor<NConcurrency::TCFuture<void> (CAppManagerInterface::CUpdateNotification _Notification)> m_fOnUpdate;
			CCallingHostInfo m_CallingHostInfo;
			CSequencer m_Sequencer{"AppManagerActor UpdateNotificationSubscription {}"_f << TCMap<CStr, CSubscription>::fs_GetKey(*this)};
			uint64 m_FirstQueuedUniqueSequence = TCLimitsInt<uint64>::mc_Max; /// Replay ends before this first live sequence number.
			TCOptional<TCPromise<void>> m_Unsubscribed;
			bool m_bWaitForResult = true;
		};

		TCFuture<void> fp_SendMissed(CStr _SubscriptionID, uint64 _LastSeenNotification);
		TCFuture<void> fp_SendToSubscriber(CStr _SubscriptionID, CAppManagerInterface::CUpdateNotification _Notification, bool _bSequence);

		CAppManagerActor *mp_pThis;
		TCMap<CStr, CSubscription> mp_Subscriptions;
		CSequencer mp_Sequencer{"AppManagerActor UpdateNotificationSequencer"};
	};
}
