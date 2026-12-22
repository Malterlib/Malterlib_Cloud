// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_Database.h"

#include <Mib/Cryptography/RandomID>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/LogError>

namespace NMib::NCloud::NAppManager
{
	using namespace NAppManagerDatabase;

	CAppManagerActor::CUpdateNotifier::CUpdateNotifier(CAppManagerActor *_pThis)
		: mp_pThis(_pThis)
	{
	}

	// The caller must authorize the host before subscribing. Destroy the returned subscription to unsubscribe.
	auto CAppManagerActor::CUpdateNotifier::f_Subscribe
		(
			CAppManagerInterface::CSubscribeUpdateNotifications &&_Params
			, CCallingHostInfo const &_CallingHostInfo
			, CDistributedAppAuditor const &_Auditor
		)
		-> NConcurrency::TCActorSubscriptionWithID<>
	{
		CStr SubscriptionID = fg_RandomID(mp_Subscriptions);
		auto &Subscription = mp_Subscriptions[SubscriptionID];
		Subscription.m_fOnUpdate = fg_Move(_Params.m_fOnNotification);
		Subscription.m_bWaitForResult = _Params.m_bWaitForNotification;
		Subscription.m_CallingHostInfo = _CallingHostInfo;

		_Auditor.f_Info(fg_Format("Subscribe to update notifications '{}'", SubscriptionID));

		if (_Params.m_LastSeenUniqueSequence != TCLimitsInt<uint64>::mc_Max)
			fp_SendMissed(SubscriptionID, _Params.m_LastSeenUniqueSequence) > fg_LogError("UpdateNotifications", "Send missed update notification failed");

		return
			(
				g_ActorSubscription / [this, SubscriptionID, Auditor = _Auditor]() -> TCFuture<void>
				{
					Auditor.f_Info(fg_Format("Unsubscribe from update notifications '{}'", SubscriptionID));

					auto pSubscription = mp_Subscriptions.f_FindEqual(SubscriptionID);
					if (!pSubscription)
						co_return {};

					// Destroy the sequencer and callback without awaiting them. A running callback may hold its place in the sequence while
					// waiting for this unsubscription to return.
					fg_Move(pSubscription->m_Sequencer).f_Destroy() > fg_LogError("UpdateNotifications", "Failed to destroy subscription sequencer");
					fg_Move(pSubscription->m_fOnUpdate).f_Destroy() > fg_LogError("UpdateNotifications", "Failed to destroy subscription");
					auto Unsubscribed = fg_Move(pSubscription->m_Unsubscribed);

					mp_Subscriptions.f_Remove(SubscriptionID);

					// Wake the delivery waiting on a permission check or callback after removing the subscription, so it can release its
					// place without waiting for that work to finish.
					if (Unsubscribed)
						Unsubscribed->f_SetResult();

					co_return {};
				}
			)
		;
	}

	TCFuture<void> CAppManagerActor::CUpdateNotifier::fp_SendMissed(CStr _SubscriptionID, uint64 _LastSeenNotification)
	{
		CSubscription *pSubscription = nullptr;
		auto OnResume = co_await fg_OnResume
			(
				[&]() -> TCAsyncResult<void>
				{
					TCAsyncResult<void> Result;
					pSubscription = mp_Subscriptions.f_FindEqual(_SubscriptionID);
					if (!pSubscription)
						Result.f_SetResult();
					return Result;
				}
			)
		;

		// Check the subscription on resume before propagating a failed turn, since unsubscribing also closes the sequencer.
		auto SequenceSubscriptionResult = co_await pSubscription->m_Sequencer.f_Sequence().f_Wrap();
		if (!SequenceSubscriptionResult)
			co_return SequenceSubscriptionResult.f_GetException();
		auto SequenceSubscription = fg_Move(*SequenceSubscriptionResult);

		// Open the database snapshot under the same sequencer used to store and queue live notifications. Read the snapshot after releasing
		// that sequencer, and replay only through the sequence before the first live delivery. A history clear can leave gaps in the
		// sequence.
		TCVector<CAppManagerInterface::CUpdateNotification> NotificationsToSend;
		{
			CActorSubscription StoreSequenceSubscription = co_await mp_Sequencer.f_Sequence();

			auto ReadTransaction = co_await mp_pThis->mp_DatabaseActor(&CDatabaseActor::f_OpenTransactionRead);

			StoreSequenceSubscription.f_Clear();

			NotificationsToSend = co_await fg_Move(ReadTransaction).f_BlockingDispatch
				(
					[_LastSeenNotification](CDatabaseActor::CTransactionRead &&_ReadTransaction)
					{
						auto iNotification = _ReadTransaction.m_Transaction.f_ReadCursor(CUpdateNotificationKey::mc_Prefix);
						iNotification.f_FindLowerBound(CUpdateNotificationKey::mc_Prefix, _LastSeenNotification);

						TCVector<CAppManagerInterface::CUpdateNotification> Return;
						for (; iNotification; ++iNotification)
						{
							auto Key = iNotification.f_Key<CUpdateNotificationKey>();
							if (Key.m_UniqueSequence <= _LastSeenNotification)
								continue;

							Return.f_Insert(fg_Move(iNotification.f_Value<CUpdateNotificationValue>().m_Notification));
						}

						return Return;
					}
					, "Error reading notification data from database"
				)
			;
		}

		for (auto &Notification : NotificationsToSend)
		{
			if (Notification.m_UniqueSequence >= pSubscription->m_FirstQueuedUniqueSequence)
				break;

			co_await fp_SendToSubscriber(_SubscriptionID, Notification, false);
		}

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CUpdateNotifier::fp_SendToSubscriber(CStr _SubscriptionID, CAppManagerInterface::CUpdateNotification _Notification, bool _bSequence)
	{
		// Keep the subscriber's turn through the permission check and callback, even when the update stops waiting. Replay already holds
		// the subscriber's turn. A removed subscription ends delivery without reporting a callback failure.
		CSubscription *pSubscription = nullptr;

		auto OnResume = co_await fg_OnResume
			(
				[&]() -> TCAsyncResult<void>
				{
					TCAsyncResult<void> Result;
					pSubscription = mp_Subscriptions.f_FindEqual(_SubscriptionID);
					if (!pSubscription)
						Result.f_SetResult();
					return Result;
				}
			)
		;

		CActorSubscription SequenceSubscription;
		if (_bSequence)
		{
			auto SequenceSubscriptionResult = co_await pSubscription->m_Sequencer.f_Sequence().f_Wrap();
			if (!SequenceSubscriptionResult)
				co_return SequenceSubscriptionResult.f_GetException();
			SequenceSubscription = fg_Move(*SequenceSubscriptionResult);
		}

		CStr AppPermission = fg_Format("AppManager/App/{}", _Notification.m_Application);

		// Race both permission and callback waits against unsubscription so either can release the turn when the subscriber leaves.
		TCPromiseFuturePair<void> CheckUnsubscribed;
		pSubscription->m_Unsubscribed = fg_Move(CheckUnsubscribed.m_Promise);

		auto HasPermissionFuture = mp_pThis->mp_Permissions.f_HasPermission("AppManager Update Event", {"AppManager/AppAll", AppPermission}, pSubscription->m_CallingHostInfo).f_Timeout
			(
				60.0
				, "Timed out waiting for permission in OnUpdate callback to {}"_f << pSubscription->m_CallingHostInfo.f_GetRealHostID()
			)
		;
		auto HasPermissionResult = co_await fg_AnyDone(fg_Move(HasPermissionFuture), fg_Move(CheckUnsubscribed.m_Future)).f_Wrap();
		pSubscription->m_Unsubscribed.f_Clear();
		if (!HasPermissionResult)
			co_return HasPermissionResult.f_GetException();

		auto &HasPermission = fg_Get<0>(*HasPermissionResult);
		if (HasPermission && *HasPermission)
		{
			TCPromiseFuturePair<void> CallbackUnsubscribed;
			pSubscription->m_Unsubscribed = fg_Move(CallbackUnsubscribed.m_Promise);

			auto CallbackResult = co_await fg_AnyDone(pSubscription->m_fOnUpdate(fg_Move(_Notification)), fg_Move(CallbackUnsubscribed.m_Future)).f_Wrap();
			pSubscription->m_Unsubscribed.f_Clear();
			if (!CallbackResult)
				co_return CallbackResult.f_GetException();
		}

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CUpdateNotifier::f_Send(CAppManagerInterface::CUpdateNotification _Notification)
	{
		TCFutureVector<void> OnUpdateResultsVector;

		{
			// Serialize sequence assignment, storage and queuing. Otherwise a slower database write could enqueue an earlier event after a
			// subscriber has already advanced its resume position.
			auto StoreSequenceSubscription = co_await mp_Sequencer.f_Sequence();

			_Notification.m_UniqueSequence = co_await mp_pThis->fp_StoreUpdateNotification(_Notification);

			for (auto &Subscription : mp_Subscriptions)
			{
				if (Subscription.m_FirstQueuedUniqueSequence == TCLimitsInt<uint64>::mc_Max)
					Subscription.m_FirstQueuedUniqueSequence = _Notification.m_UniqueSequence;

				auto Future = fp_SendToSubscriber(mp_Subscriptions.fs_GetKey(Subscription), _Notification, true);

				// The callbacks of the subscriber can be slow to return, so the update waits at most m_Timeout for its notification to be handled.
				// The notification is still sent in its turn after that.
				// The permission check runs in the turn too, so a callback of a subscriber that is still running also holds up the updates of applications
				// that the subscriber has no access to, at most for that time: subscribers that wait for their notifications return from them promptly.
				// A subscriber whose callback never returns while its connection stays open keeps a queued delivery per notification, which is one per
				// update stage: subscribers are trusted AppManager peers and tools that return from their callbacks, and a lost connection ends the
				// subscription with its queue.
				if (Subscription.m_bWaitForResult)
					fg_Move(Future).f_Timeout(m_Timeout, "Timed out waiting for OnUpdate callback to {}"_f << Subscription.m_CallingHostInfo.f_GetRealHostID()) > OnUpdateResultsVector;
				else
					fg_Move(Future) > fg_LogWarning("UpdateNotifications", "Send non-waiting update notification failed");
			}
		}

		auto Result = co_await fg_AllDone(OnUpdateResultsVector).f_Wrap();

		if (!Result)
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to send update notification: {}", Result.f_GetExceptionStr());

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CUpdateNotifier::f_DestroySubscriptions()
	{
		TCFutureVector<void> Destroys;

		for (auto &Subscription : mp_Subscriptions)
		{
			if (Subscription.m_fOnUpdate)
				fg_Move(Subscription.m_fOnUpdate).f_Destroy() > Destroys;

			// Close the sequencer without waiting for a running callback to release its turn.
			fg_Move(Subscription.m_Sequencer).f_Destroy() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy update notification sequencer");
		}
		mp_Subscriptions.f_Clear();

		co_await fg_AllDone(Destroys).f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy update notification subscriptions");

		co_return {};
	}

	void CAppManagerActor::CUpdateNotifier::f_DestroySequencer()
	{
		fg_Move(mp_Sequencer).f_Destroy() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy update notification sequencer");
	}
}
