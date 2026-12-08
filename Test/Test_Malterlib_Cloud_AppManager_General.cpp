// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Test_Malterlib_Cloud_AppManager.h"

#ifdef DPlatformFamily_Windows
#	include <Windows.h>
#endif

static fp64 gs_Timeout = 120.0 * NMib::NTest::gc_TimeoutMultiplier;

static constexpr ch8 const gc_FailingPreUpdateScript[] =
	{
#embed "Test_Malterlib_Cloud_AppManager_General_FailingPreUpdate.sh"
		, '\0'
	}
;

struct CAppManager_General_Tests : public NMib::NTest::CTest
{
	struct CApplicationKey
	{
		auto operator <=> (CApplicationKey const &_Right) const noexcept = default;

		template <typename tf_CStr>
		void f_Format(tf_CStr &o_Str) const;

		CStr m_AppName;
		umint m_iAppManager;
	};

	struct CUpdateNotificationsApplicationState
	{
		template <typename tf_CStr>
		void f_Format(tf_CStr &o_Str) const;

		void f_Clear();

		TCSet<CApplicationKey> m_InProgress;
		umint m_nMaxInProgress = 0;

		TCMap<CApplicationKey, CAppManagerInterface::EUpdateStage> m_LastInStage;
		TCMap<CApplicationKey, CAppManagerInterface::EUpdateStage> m_LastInStageCoordination;
		TCMap<CAppManagerInterface::EUpdateStage, TCSet<CApplicationKey>> m_InStage;
		TCMap<CAppManagerInterface::EUpdateStage, TCSet<CApplicationKey>> m_InStageCoordination;

		TCMap<CAppManagerInterface::EUpdateStage, zmint> m_MaxInStage;
		TCMap<CAppManagerInterface::EUpdateStage, zmint> m_MaxInStageCoordination;
		TCVector<CStr> m_Errors;
		TCAtomic<umint> m_nSuccess = 0;
		TCAtomic<umint> m_nFinished = 0;
	};

	struct CUpdateNotificationsState : CAllowUnsafeThis
	{
		CUpdateNotificationsState();

		void f_Destroy();

		void f_Clear();

		void f_Signal();

		TCFuture<bool> f_Wait();

		bool m_bSignalCompletion = false;
		TCVector<CActorSubscription> m_Subscriptions;
		TCMap<CStr, CUpdateNotificationsApplicationState> m_Applications;
		TCMap<umint, TCMap<CStr, CUpdateNotificationsApplicationState>> m_ApplicationsPerAppmanager;
		CUpdateNotificationsApplicationState m_AllApplications;
		umint m_nAppsInProgress = 0;
		umint m_nMaxAppsInProgress = 0;
		TCMap<umint, zmint> m_AppsInProgressPerAppManager;
		TCMap<umint, zmint> m_MaxAppsInProgressPerAppManager;
		umint m_nMaxAppsInProgressPerAppManager = 0;
		TCVector<TCPromise<void>> m_WaitingSignals;
	};

	void f_DoTests();
};

template <typename tf_CStr>
void CAppManager_General_Tests::CApplicationKey::f_Format(tf_CStr &o_Str) const
{
	o_Str += typename tf_CStr::CFormat("{}:{}") << m_AppName << m_iAppManager;
}

template <typename tf_CStr>
void CAppManager_General_Tests::CUpdateNotificationsApplicationState::f_Format(tf_CStr &o_Str) const
{
	o_Str += typename tf_CStr::CFormat("InProgress: {}\n") << m_InProgress;
	o_Str += typename tf_CStr::CFormat("LastInStage: {}\n") << m_LastInStage;
	o_Str += typename tf_CStr::CFormat("LastInStageCoordination: {}\n") << m_LastInStageCoordination;
	o_Str += typename tf_CStr::CFormat("InStage: {}\n") << m_InStage;
	o_Str += typename tf_CStr::CFormat("InStageCoordination: {}\n") << m_InStageCoordination;
	o_Str += typename tf_CStr::CFormat("MaxInStage: {}\n") << m_MaxInStage;
	o_Str += typename tf_CStr::CFormat("MaxInStageCoordination: {}\n") << m_MaxInStageCoordination;
	o_Str += typename tf_CStr::CFormat("nSuccess: {}\n") << m_nSuccess.f_Load();
	o_Str += typename tf_CStr::CFormat("nFinished: {}\n") << m_nFinished.f_Load();
}

void CAppManager_General_Tests::CUpdateNotificationsApplicationState::f_Clear()
{
	m_InProgress.f_Clear();
	m_LastInStage.f_Clear();
	m_InStage.f_Clear();
	m_MaxInStage.f_Clear();
	m_Errors.f_Clear();
	m_nMaxInProgress = 0;
	m_nSuccess = 0;
	m_nFinished = 0;
}

CAppManager_General_Tests::CUpdateNotificationsState::CUpdateNotificationsState()
{
}

void CAppManager_General_Tests::CUpdateNotificationsState::f_Destroy()
{
	TCFutureVector<void> Destroys;
	for (auto &Subscription : m_Subscriptions)
		Subscription->f_Destroy() > Destroys;
	fg_AllDoneWrapped(Destroys).f_DiscardResult();
	f_Clear();
}

void CAppManager_General_Tests::CUpdateNotificationsState::f_Clear()
{
	for (auto &Application : m_Applications)
		Application.f_Clear();

	for (auto &AppManager : m_ApplicationsPerAppmanager)
	{
		for (auto &Application : AppManager)
			Application.f_Clear();
	}

	m_AllApplications.f_Clear();
	m_AppsInProgressPerAppManager.f_Clear();
	m_MaxAppsInProgressPerAppManager.f_Clear();
	m_nAppsInProgress = 0;
	m_nMaxAppsInProgress = 0;
	m_nMaxAppsInProgressPerAppManager = 0;
}

void CAppManager_General_Tests::CUpdateNotificationsState::f_Signal()
{
	m_bSignalCompletion = true;
	auto ToWake = fg_Move(m_WaitingSignals);
	for (auto &Promise : ToWake)
		Promise.f_SetResult();
}

TCFuture<bool> CAppManager_General_Tests::CUpdateNotificationsState::f_Wait()
{
	auto Future = m_WaitingSignals.f_Insert().f_Future();
	auto Result = co_await fg_Move(Future).f_Timeout(gs_Timeout, "Timed out waiting for notification state").f_Wrap();
	co_return !Result;
}

namespace
{
	// Holds its first notification of TestApp, of m_HoldStage when it is set, until it is released, as a subscriber that is slow to handle it
	struct CHeldSubscriber
	{
		CHeldSubscriber(TCSharedPointer<CTestStateChanges> const &_pChanges);

		TCVector<CAppManagerInterface::CUpdateNotification> m_Notifications;
		TCPromise<void> m_Release;
		NTime::CStopwatch m_HeldStopwatch;
		TCSharedPointer<CTestStateChanges> m_pChanges;
		TCOptional<CAppManagerInterface::EUpdateStage> m_HoldStage;
		umint m_nHandling = 0;
		umint m_nMaxHandling = 0;
		bool m_bHold = true;
		bool m_bHeld = false;
	};

	CHeldSubscriber::CHeldSubscriber(TCSharedPointer<CTestStateChanges> const &_pChanges)
		: m_pChanges(_pChanges)
	{
	}

	auto fg_HeldSubscriberCallback(TCSharedPointer<CHeldSubscriber> const &_pHeld)
	{
		return g_ActorFunctor / [_pHeld](CAppManagerInterface::CUpdateNotification _Notification) -> TCFuture<void>
			{
				++_pHeld->m_nHandling;
				_pHeld->m_nMaxHandling = fg_Max(_pHeld->m_nMaxHandling, _pHeld->m_nHandling);

				bool bHold = _pHeld->m_bHold && _Notification.m_Application == "TestApp" && (!_pHeld->m_HoldStage || *_pHeld->m_HoldStage == _Notification.m_Stage);
				if (bHold)
				{
					_pHeld->m_bHold = false;
					_pHeld->m_bHeld = true;
					_pHeld->m_HeldStopwatch.f_Start();
				}

				_pHeld->m_Notifications.f_Insert(fg_Move(_Notification));
				_pHeld->m_pChanges->f_Changed();

				if (bHold)
					co_await _pHeld->m_Release.f_Future();

				--_pHeld->m_nHandling;

				co_return {};
			}
		;
	}

	void fg_ReleaseHeldSubscriber(TCSharedPointer<CHeldSubscriber> const &_pHeld)
	{
		if (!_pHeld->m_Release.f_IsSet())
			_pHeld->m_Release.f_SetResult();
	}

	TCVector<uint64> fg_UpdateSequences(TCVector<CAppManagerInterface::CUpdateNotification> const &_Notifications, CVersionManager::CVersionID const &_VersionID)
	{
		TCVector<uint64> Sequences;
		for (auto &Notification : _Notifications)
		{
			if (Notification.m_Application == "TestApp" && Notification.m_VersionID.m_VersionID == _VersionID)
				Sequences.f_Insert(Notification.m_UniqueSequence);
		}
		return Sequences;
	}

	bool fg_UpdateFinished(TCVector<CAppManagerInterface::CUpdateNotification> const &_Notifications, CVersionManager::CVersionID const &_VersionID)
	{
		for (auto &Notification : _Notifications)
		{
			if
			(
				Notification.m_Application == "TestApp"
				&& Notification.m_VersionID.m_VersionID == _VersionID
				&& !Notification.m_bCoordinateWait
				&& Notification.m_Stage == CAppManagerInterface::EUpdateStage_Finished
			)
			{
				return true;
			}
		}

		return false;
	}

	bool fg_SequenceAfter(TCVector<CAppManagerInterface::CUpdateNotification> const &_Notifications, CVersionManager::CVersionID const &_VersionID, uint64 _Sequence)
	{
		for (auto &Sequence : fg_UpdateSequences(_Notifications, _VersionID))
		{
			if (Sequence > _Sequence)
				return true;
		}
		return false;
	}

	// Stops the AppManager while a subscriber that waits for its notifications holds the notification of _HoldStage of a TestApp update. Returns
	// the version of the update and the state that the AppManager saved for the application.
	TCFuture<TCTuple<CVersionManager::CVersionID, CEJsonSorted>> fg_ShutdownDuringUpdateNotification(CStr _HelperName, CAppManagerInterface::EUpdateStage _HoldStage)
	{
		CAppManagerTestHelper::EOption Options
			= CAppManagerTestHelper::EOption_EnableVersionManager
			| CAppManagerTestHelper::EOption_DisablePatchMonitoring
			| CAppManagerTestHelper::EOption_DisableDiskMonitoring
			| CAppManagerTestHelper::EOption_DisableApplicationStatusSensors
			| CAppManagerTestHelper::EOption_DisableEncryptionStatusSensors
		;

		if (fg_TestReportFlags() & ETestReportFlag_EnableLogs)
			Options |= CAppManagerTestHelper::EOption_EnableOtherOutput;

		CAppManagerTestHelper AppManagerTestHelper(_HelperName, Options, gs_Timeout);
		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(1);

		auto &State = *AppManagerTestHelper.m_pState;
		auto &AppManagerInfo = *State.m_AppManagerInfos.f_FindAny();

		TCSharedPointer<CTestStateChanges> pChanges = fg_Construct();

		TCSharedPointer<CHeldSubscriber> pHeld = fg_Construct(pChanges);
		pHeld->m_HoldStage = _HoldStage;
		auto ReleaseHeld = g_OnScopeExit / [pHeld]
			{
				fg_ReleaseHeldSubscriber(pHeld);
			}
		;

		TCActorSubscriptionWithID<> HeldSubscription = co_await AppManagerInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
			(
				CAppManagerInterface::CSubscribeUpdateNotifications
				{
					.m_fOnNotification = fg_HeldSubscriberCallback(pHeld)
				}
			)
			.f_Timeout(gs_Timeout, "Timed out subscribing to update notifications")
		;

		auto &PackageInfo = State.m_PackageInfo;
		++PackageInfo.m_VersionID.m_VersionID.m_Revision;
		co_await
			(
				g_Dispatch / [=, VersionManagerHelper = State.m_VersionManagerHelper, VersionManager = State.m_VersionManager, TestAppArchive = State.m_TestAppArchive]() -> TCFuture<void>
				{
					co_await VersionManagerHelper.f_Upload(VersionManager, "TestApp", PackageInfo.m_VersionID, PackageInfo.m_VersionInfo, TestAppArchive);
					co_return {};
				}
			)
			.f_Timeout(gs_Timeout, "Timed out uploading test app")
		;
		auto HeldVersionID = PackageInfo.m_VersionID.m_VersionID;

		co_await pChanges->f_WaitFor
			(
				"the held callback"
				, gs_Timeout
				, [&]
				{
					return pHeld->m_bHeld;
				}
			)
		;

		NTime::CStopwatch Stopwatch(true);
		co_await AppManagerInfo.m_Launch->f_Destroy().f_Timeout(gs_Timeout, "Timed out stopping the AppManager");
		AppManagerInfo.m_Launch.f_Clear();
		DMibExpect(Stopwatch.f_GetTime(), <, 30.0);

		// The subscription ended with the AppManager
		HeldSubscription.f_Clear();

		CStr StateFile = AppManagerInfo.m_RootDirectory / "AppManagerState.json";
		CEJsonSorted Application = co_await
			(
				g_Dispatch / [StateFile]() -> TCFuture<CEJsonSorted>
				{
					co_await ECoroutineFlag_CaptureExceptions;

					CEJsonSorted StateJson = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile));
					co_return fg_Move(StateJson["Applications"]["TestApp"]);
				}
			)
			.f_Timeout(gs_Timeout, "Timed out reading state")
		;

		co_return fg_Tuple(HeldVersionID, fg_Move(Application));
	}
}

void CAppManager_General_Tests::f_DoTests()
{
	DMibTestSuite("Upgrades") -> TCFuture<void>
	{
		CAppManagerTestHelper::EOption Options
			= CAppManagerTestHelper::EOption_EnableVersionManager | CAppManagerTestHelper::EOption_DisablePatchMonitoring | CAppManagerTestHelper::EOption_DisableDiskMonitoring
		;

		if (fg_TestReportFlags() & ETestReportFlag_EnableLogs)
			Options |= CAppManagerTestHelper::EOption_EnableOtherOutput;

		CAppManagerTestHelper AppManagerTestHelper("AppManagerTests", Options, gs_Timeout);
		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		auto RootDirectory = AppManagerTestHelper.f_RootDirectory();

		auto &PackageInfo = AppManagerTestHelper.m_pState->m_PackageInfo;
		auto &TestAppArchive = AppManagerTestHelper.m_pState->m_TestAppArchive;
		auto &VersionManager = AppManagerTestHelper.m_pState->m_VersionManager;
		auto &AppManagers = AppManagerTestHelper.m_pState->m_AppManagerInfos;

		// Copy AppManagers to their directories
		umint nAppManagers = 10;
#if DMibPPtrBits <= 32
		nAppManagers = 2;
#elif defined(DMibSanitizerEnabled_Address) || defined(DMibSanitizerEnabled_Thread)
		nAppManagers = 2;
#endif
		co_await AppManagerTestHelper.f_Setup(nAppManagers);

		// Update Application
		auto fUpdateTestApp = [&](TCSet<CStr> _Tags) -> CUnsafeFuture
			{
				++PackageInfo.m_VersionID.m_VersionID.m_Revision;
				PackageInfo.m_VersionInfo.m_Tags = _Tags;
				co_await
					(
						g_Dispatch / [=, VersionManagerHelper = AppManagerTestHelper.m_pState->m_VersionManagerHelper]() -> TCFuture<void>
						{
							co_await VersionManagerHelper.f_Upload(VersionManager, "TestApp", PackageInfo.m_VersionID, PackageInfo.m_VersionInfo, TestAppArchive);
							co_return {};
						}
					)
					.f_Timeout(gs_Timeout, "Timed out waiting for test app to update")
				;
				co_return {};
			}
		;

		auto fTagApp = [&](CStr _Name, TCSet<CStr> _Tags) -> CUnsafeFuture
			{
				CVersionManager::CChangeTags ChangeTags;
				ChangeTags.m_AddTags = _Tags;
				ChangeTags.m_Application = _Name;
				ChangeTags.m_VersionID = PackageInfo.m_VersionID.m_VersionID;
				co_await VersionManager.f_CallActor(&CVersionManager::f_ChangeTags)(fg_Move(ChangeTags)).f_Timeout(gs_Timeout, "Timed out waiting change tags to finish");

				co_return {};
			}
		;

		auto fProcessApplicationState = []
			(CUpdateNotificationsApplicationState &_State, CAppManagerInterface::CUpdateNotification const &_Notification, CApplicationKey const &_ApplicationKey)
			{
				if (!_Notification.m_bCoordinateWait)
				{
					if (auto pInStage = _State.m_LastInStage.f_FindEqual(_ApplicationKey))
						_State.m_InStage[*pInStage].f_Remove(_ApplicationKey);
					_State.m_InStage[_Notification.m_Stage][_ApplicationKey];
					_State.m_MaxInStage[_Notification.m_Stage] = fg_Max(_State.m_MaxInStage[_Notification.m_Stage], _State.m_InStage[_Notification.m_Stage].f_GetLen());
					_State.m_LastInStage[_ApplicationKey] = _Notification.m_Stage;
				}

				if (auto pInStage = _State.m_LastInStageCoordination.f_FindEqual(_ApplicationKey))
					_State.m_InStageCoordination[*pInStage].f_Remove(_ApplicationKey);
				_State.m_InStageCoordination[_Notification.m_Stage][_ApplicationKey];
				_State.m_MaxInStageCoordination[_Notification.m_Stage] = fg_Max
					(
						_State.m_MaxInStageCoordination[_Notification.m_Stage]
						, _State.m_InStageCoordination[_Notification.m_Stage].f_GetLen()
					)
				;
				_State.m_LastInStageCoordination[_ApplicationKey] = _Notification.m_Stage;

				if (_Notification.m_Stage == CAppManagerInterface::EUpdateStage_Failed)
				{
					_State.m_InProgress.f_Remove(_ApplicationKey);
					_State.m_Errors.f_Insert(_Notification.m_Message);
					++_State.m_nFinished;
				}
				else if (!_Notification.m_bCoordinateWait && _Notification.m_Stage == CAppManagerInterface::EUpdateStage_Finished)
				{
					_State.m_InProgress.f_Remove(_ApplicationKey);
					++_State.m_nFinished;
					++_State.m_nSuccess;
				}
				else if (!_Notification.m_bCoordinateWait && _Notification.m_Stage >= CAppManagerInterface::EUpdateStage_StopOldApp)
				{
					_State.m_InProgress[_ApplicationKey];
					_State.m_nMaxInProgress = fg_Max(_State.m_nMaxInProgress, _State.m_InProgress.f_GetLen());
				}
			}
		;

		TCSharedPointer<CUpdateNotificationsState> pUpdateNotificationsState = fg_Construct();

		pUpdateNotificationsState->m_Applications["TestApp"];
		pUpdateNotificationsState->m_Applications["TestApp2"];

		auto CleanupNotifications = g_OnScopeExit / [&]
			{
				pUpdateNotificationsState->f_Destroy();
			}
		;

		auto &UpdateNotificationState = *pUpdateNotificationsState;

		TCSharedPointer<CStr> pUpdateType = fg_Construct();

		// Subscribe for notifications
		{
			TCFutureVector<void> AppCommandResults;
			umint iAppManager = 0;
			for (auto &AppManager : AppManagers)
			{
				TCPromiseFuturePair<void> Promise;
				AppManager.m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
					(
						CAppManagerInterface::CSubscribeUpdateNotifications
						{
							.m_fOnNotification = g_ActorFunctor / [pUpdateNotificationsState, iAppManager, fProcessApplicationState]
							(CAppManagerInterface::CUpdateNotification _Notification) -> TCFuture<void>
							{
								CApplicationKey ApplicationKey{_Notification.m_Application, iAppManager};

								auto &WholeState = *pUpdateNotificationsState;

								fProcessApplicationState(WholeState.m_Applications[_Notification.m_Application], _Notification, ApplicationKey);
								fProcessApplicationState(WholeState.m_ApplicationsPerAppmanager[iAppManager][_Notification.m_Application], _Notification, ApplicationKey);
								fProcessApplicationState(WholeState.m_AllApplications, _Notification, ApplicationKey);
								//DMibConOut("{} {a-,sj9} {} {vs}\n", iAppManager, _Notification.m_Application, _Notification.m_Stage,
								//	WholeState.m_ApplicationsPerAppmanager[iAppManager][_Notification.m_Application].m_MaxInStage);
								//DMibConOut("{} N {a-,sj9} {} {vs}\n", iAppManager, _Notification.m_Application, _Notification.m_Stage,
								//	WholeState.m_Applications[_Notification.m_Application].m_MaxInStage);
								//DMibConOut("{} C {a-,sj9} {} {vs}\n", iAppManager, _Notification.m_Application, _Notification.m_Stage,
								//	WholeState.m_Applications[_Notification.m_Application].m_MaxInStageCoordination);
								//DMibConOut("{a-,sj9} {} {vs}\n", _Notification.m_Application, CAppManagerInterface::EUpdateStage_StopOldApp, WholeState.m_AllApplications.m_MaxInStage);

								WholeState.m_nAppsInProgress = 0;
								for (auto &App : WholeState.m_Applications)
								{
									if (!App.m_InProgress.f_IsEmpty())
										++WholeState.m_nAppsInProgress;
								}
								WholeState.m_nMaxAppsInProgress = fg_Max(WholeState.m_nAppsInProgress, WholeState.m_nMaxAppsInProgress);

								WholeState.m_nMaxAppsInProgressPerAppManager = 0;
								for (auto &AppManager : WholeState.m_ApplicationsPerAppmanager)
								{
									auto &iAppManager = WholeState.m_ApplicationsPerAppmanager.fs_GetKey(AppManager);
									WholeState.m_AppsInProgressPerAppManager[iAppManager] = 0;
									for (auto &App : AppManager)
									{
										if (!App.m_InProgress.f_IsEmpty())
											++WholeState.m_AppsInProgressPerAppManager[iAppManager];
									}
									WholeState.m_MaxAppsInProgressPerAppManager[iAppManager] = fg_Max
										(
											WholeState.m_AppsInProgressPerAppManager[iAppManager]
											, WholeState.m_MaxAppsInProgressPerAppManager[iAppManager]
										)
									;
									WholeState.m_nMaxAppsInProgressPerAppManager = fg_Max
										(
											WholeState.m_nMaxAppsInProgressPerAppManager
											, WholeState.m_MaxAppsInProgressPerAppManager[iAppManager]
										)
									;
								}

								WholeState.f_Signal();

								co_return {};
							}
						}
					)
					> fg_Move(Promise.m_Promise) / [pUpdateNotificationsState, Promise = fg_Move(Promise.m_Promise)](NConcurrency::TCActorSubscriptionWithID<> &&_Subscription)
					{
						pUpdateNotificationsState->m_Subscriptions.f_Insert(fg_Move(_Subscription));
						Promise.f_SetResult();
					}
				;

				fg_Move(Promise.m_Future) > AppCommandResults;
				++iAppManager;
			}
			DMibTestMark;
			co_await fg_AllDone(AppCommandResults).f_Timeout(gs_Timeout, "Timed out waiting update notification subscriptions");
		}

		auto fWaitForAllUpdated = [&](CStr _Application) -> CUnsafeFuture
			{
				auto &ApplicationState = pUpdateNotificationsState->m_Applications[_Application];
				NTime::CStopwatch Stopwatch{true};
				while (true)
				{
					if (ApplicationState.m_nFinished == nAppManagers)
						break;
					if (Stopwatch.f_GetTime() > gs_Timeout * 4.0)
						DMibError("Timed out waiting for all apps to update.\n{}\n"_f << ApplicationState);
					co_await pUpdateNotificationsState->f_Wait();
				}

				DMibTestMark;

				co_return {};
			}
		;

		auto fSetUpdateType = [&](CStr _AppName, CStr _UpdateType) -> CUnsafeFuture
			{
				PackageInfo.m_VersionInfo.m_ExtraInfo["ExecutableParameters"] = _["--update-type", _UpdateType, "--daemon-run-standalone"];
				TCFutureVector<void> AppCommandResults;
				for (auto &AppManager : AppManagers)
				{
					CAppManagerInterface::CApplicationChangeSettings ChangeSettings;
					CAppManagerInterface::CApplicationSettings Settings;
					Settings.m_ExecutableParameters = {"--update-type", _UpdateType, "--daemon-run-standalone"};

					AppManager.m_Interface.f_CallActor(&CAppManagerInterface::f_ChangeSettings)(_AppName, ChangeSettings, Settings) > AppCommandResults;
				}
				co_await fg_AllDone(AppCommandResults).f_Timeout(gs_Timeout, "Timed out waiting for update type change");
				*pUpdateType = _UpdateType;

				co_return {};
			}
		;

		auto fSetUpdateGroup = [&](CStr _AppName, CStr _Group) -> CUnsafeFuture
			{
				TCFutureVector<void> AppCommandResults;
				for (auto &AppManager : AppManagers)
				{
					CAppManagerInterface::CApplicationChangeSettings ChangeSettings;
					CAppManagerInterface::CApplicationSettings Settings;
					Settings.m_UpdateGroup = _Group;

					AppManager.m_Interface.f_CallActor(&CAppManagerInterface::f_ChangeSettings)(_AppName, ChangeSettings, Settings) > AppCommandResults;
				}
				co_await fg_AllDone(AppCommandResults).f_Timeout(gs_Timeout, "Timed out waiting for update group change");

				co_return {};
			}
		;

		auto fSetPreUpdateScriptApp0 = [&](CStr _AppName, CStr _Script) -> CUnsafeFuture
			{
				TCFutureVector<void> AppCommandResults;
				auto &AppManager = *AppManagers.f_FindSmallest();
				{
					CAppManagerInterface::CApplicationChangeSettings ChangeSettings;
					CAppManagerInterface::CApplicationSettings Settings;
					Settings.m_UpdateScriptPreUpdate = _Script;

					AppManager.m_Interface.f_CallActor(&CAppManagerInterface::f_ChangeSettings)(_AppName, ChangeSettings, Settings) > AppCommandResults;
				}
				co_await fg_AllDone(AppCommandResults).f_Timeout(gs_Timeout, "Timed out waiting for pre update script change");

				co_return {};
			}
		;

		co_await AppManagerTestHelper.f_CheckCloudManager(1);

		{
			DMibTestPath("Update Independent");
			DMibTestMark;
			co_await fSetUpdateType("TestApp", "Independent");
			DMibTestMark;
			UpdateNotificationState.f_Clear();
			DMibTestMark;
			co_await fUpdateTestApp({"TestTag"});
			DMibTestMark;
			co_await fWaitForAllUpdated("TestApp");

			DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nSuccess.f_Load(), ==, nAppManagers);
			DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nMaxInProgress, >=, 1u);
		}
		{
			DMibTestPath("Update OneAtATime");
			DMibTestMark;
			co_await fSetUpdateType("TestApp", "OneAtATime");
			DMibTestMark;
			UpdateNotificationState.f_Clear();
			DMibTestMark;
			co_await fUpdateTestApp({"TestTag"});
			DMibTestMark;
			co_await fWaitForAllUpdated("TestApp");

			DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nSuccess.f_Load(), ==, nAppManagers);
			DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nMaxInProgress, ==, 1);
			DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_MaxInStage[CAppManagerInterface::EUpdateStage_StopOldApp], ==, 1);
		}
		{
			DMibTestPath("Update AllAtOnce");
			DMibTestMark;
			co_await fSetUpdateType("TestApp", "AllAtOnce");
			DMibTestMark;
			UpdateNotificationState.f_Clear();
			DMibTestMark;
			co_await fUpdateTestApp({"TestTag"});
			DMibTestMark;
			co_await fWaitForAllUpdated("TestApp");

			DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nSuccess.f_Load(), ==, nAppManagers);
			DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nMaxInProgress, >=, 1u);
			DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_MaxInStageCoordination[CAppManagerInterface::EUpdateStage_StopOldApp], ==, nAppManagers);
		}

		{
			DMibTestPath("Fail Update");
			UpdateNotificationState.f_Clear();
			DMibTestMark;
			CStr ScriptPath = RootDirectory / "FailingPreUpdate.sh";
			CFile::fs_WriteStringToFile(ScriptPath, gc_FailingPreUpdateScript, false);

			co_await fSetPreUpdateScriptApp0("TestApp", ScriptPath);
			DMibTestMark;
			co_await fUpdateTestApp({"TestTag"});
			DMibTestMark;
			co_await fWaitForAllUpdated("TestApp");

			DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_Errors.f_GetLen(), ==, 1);
			if (UpdateNotificationState.m_Applications["TestApp"].m_Errors.f_GetLen())
			{
#if DMibPPtrBits < 64
				static constexpr smint c_MaxSize = 64 * 1024;
#else
				static constexpr smint c_MaxSize = 512 * 1024;
#endif
				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_Errors[0].f_GetLen(), >=, c_MaxSize - 548);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_Errors[0].f_GetLen(), <=, c_MaxSize);
			}

			DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nSuccess.f_Load(), ==, nAppManagers - 1);
			DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nMaxInProgress, >=, 1u);
			DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_MaxInStageCoordination[CAppManagerInterface::EUpdateStage_StopOldApp], ==, nAppManagers);

			co_await fSetPreUpdateScriptApp0("TestApp", "");
		}

		if (!NMib::NTest::fg_GroupActive("Expensive"))
			co_return {};

		co_await AppManagerTestHelper.f_InstallTestApp("TestApp2", "TestTag2", "TestGroup2");

		for (umint iVariant = 0; iVariant < 2; ++iVariant)
		{
			CStr Path;
			if (iVariant == 0)
			{
				Path = "Same Update Group";
				DMibTestMark;
				co_await fSetUpdateGroup("TestApp", "TestGroup");
				DMibTestMark;
				co_await fSetUpdateGroup("TestApp2", "TestGroup");
			}
			else
			{
				Path = "Separate Update Group";
				DMibTestMark;
				co_await fSetUpdateGroup("TestApp", "TestGroup");
				DMibTestMark;
				co_await fSetUpdateGroup("TestApp2", "TestGroup2");
			}
			DMibTestPath(Path);
			{
				DMibTestPath("AllAtOnce AllAtOnce");
				co_await fSetUpdateType("TestApp", "AllAtOnce");
				DMibTestMark;
				co_await fSetUpdateType("TestApp2", "AllAtOnce");
				UpdateNotificationState.f_Clear();
				DMibTestMark;
				co_await fUpdateTestApp({});
				DMibTestMark;
				co_await fTagApp("TestApp", {"TestTag", "TestTag2"});
				DMibTestMark;
				co_await fWaitForAllUpdated("TestApp");
				DMibTestMark;
				co_await fWaitForAllUpdated("TestApp2");

				if (iVariant == 0)
					DMibExpect(UpdateNotificationState.m_nMaxAppsInProgress, ==, 2u);
				else
					DMibExpect(UpdateNotificationState.m_nMaxAppsInProgress, ==, 1u);

				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nSuccess.f_Load(), ==, nAppManagers);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nMaxInProgress, >=, 1u);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_MaxInStageCoordination[CAppManagerInterface::EUpdateStage_StopOldApp], ==, nAppManagers);

				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_nSuccess.f_Load(), ==, nAppManagers);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_nMaxInProgress, >=, 1u);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_MaxInStageCoordination[CAppManagerInterface::EUpdateStage_StopOldApp], ==, nAppManagers);

				DMibExpect(UpdateNotificationState.m_AllApplications.m_nSuccess.f_Load(), ==, nAppManagers * 2u);
				if (iVariant == 0)
					DMibExpect(UpdateNotificationState.m_AllApplications.m_nMaxInProgress, ==, nAppManagers * 2u);
				else
					DMibExpect(UpdateNotificationState.m_AllApplications.m_nMaxInProgress, ==, nAppManagers);
				DMibExpect(UpdateNotificationState.m_AllApplications.m_MaxInStageCoordination[CAppManagerInterface::EUpdateStage_StopOldApp], ==, nAppManagers * 2u);
			}
			{
				DMibTestPath("OneAtATime OneAtATime");
				co_await fSetUpdateType("TestApp", "OneAtATime");
				DMibTestMark;
				co_await fSetUpdateType("TestApp2", "OneAtATime");
				UpdateNotificationState.f_Clear();
				DMibTestMark;
				co_await fUpdateTestApp({});
				DMibTestMark;
				co_await fTagApp("TestApp", {"TestTag", "TestTag2"});
				DMibTestMark;
				co_await fWaitForAllUpdated("TestApp");
				DMibTestMark;
				co_await fWaitForAllUpdated("TestApp2");

				DMibExpect(UpdateNotificationState.m_nMaxAppsInProgress, ==, 1u);

				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nSuccess.f_Load(), ==, nAppManagers);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nMaxInProgress, ==, 1u);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_MaxInStage[CAppManagerInterface::EUpdateStage_StopOldApp], ==, 1u);

				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_nSuccess.f_Load(), ==, nAppManagers);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_nMaxInProgress, ==, 1u);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_MaxInStage[CAppManagerInterface::EUpdateStage_StopOldApp], ==, 1u);

				DMibExpect(UpdateNotificationState.m_AllApplications.m_nSuccess.f_Load(), ==, nAppManagers * 2u);
				DMibExpect(UpdateNotificationState.m_AllApplications.m_nMaxInProgress, ==, 1u);
				DMibExpect(UpdateNotificationState.m_AllApplications.m_MaxInStage[CAppManagerInterface::EUpdateStage_StopOldApp], ==, 1u);
			}
			{
				DMibTestPath("AllAtOnce OneAtATime");
				co_await fSetUpdateType("TestApp", "AllAtOnce");
				DMibTestMark;
				co_await fSetUpdateType("TestApp2", "OneAtATime");
				UpdateNotificationState.f_Clear();
				DMibTestMark;
				co_await fUpdateTestApp({});
				DMibTestMark;
				co_await fTagApp("TestApp", {"TestTag", "TestTag2"});
				DMibTestMark;
				co_await fWaitForAllUpdated("TestApp");
				DMibTestMark;
				co_await fWaitForAllUpdated("TestApp2");

				DMibExpect(UpdateNotificationState.m_nMaxAppsInProgress, >=, 1u);

				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nSuccess.f_Load(), ==, nAppManagers);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nMaxInProgress, >=, 1u);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_MaxInStageCoordination[CAppManagerInterface::EUpdateStage_StopOldApp], ==, nAppManagers);

				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_nSuccess.f_Load(), ==, nAppManagers);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_nMaxInProgress, ==, 1u);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_MaxInStage[CAppManagerInterface::EUpdateStage_StopOldApp], ==, 1u);

				DMibExpect(UpdateNotificationState.m_AllApplications.m_nSuccess.f_Load(), ==, nAppManagers * 2u);
				DMibExpect(UpdateNotificationState.m_AllApplications.m_nMaxInProgress, >=, 1u);
				DMibExpect(UpdateNotificationState.m_AllApplications.m_MaxInStage[CAppManagerInterface::EUpdateStage_StopOldApp], >=, 1u);
			}
			{
				DMibTestPath("AllAtOnce Independent");
				co_await fSetUpdateType("TestApp", "AllAtOnce");
				DMibTestMark;
				co_await fSetUpdateType("TestApp2", "Independent");
				UpdateNotificationState.f_Clear();
				DMibTestMark;
				co_await fUpdateTestApp({});
				DMibTestMark;
				co_await fTagApp("TestApp", {"TestTag"});
				DMibTestMark;
				co_await fTagApp("TestApp", {"TestTag2"});
				DMibTestMark;
				co_await fWaitForAllUpdated("TestApp");
				DMibTestMark;
				co_await fWaitForAllUpdated("TestApp2");

				DMibExpect(UpdateNotificationState.m_nMaxAppsInProgressPerAppManager, ==, 1u);

				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nSuccess.f_Load(), ==, nAppManagers);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nMaxInProgress, >=, 1u);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_MaxInStageCoordination[CAppManagerInterface::EUpdateStage_StopOldApp], ==, nAppManagers);

				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_nSuccess.f_Load(), ==, nAppManagers);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_nMaxInProgress, >=, 1u);
			}
			{
				DMibTestPath("OneAtATime Independent");
				co_await fSetUpdateType("TestApp", "OneAtATime");
				DMibTestMark;
				co_await fSetUpdateType("TestApp2", "Independent");
				UpdateNotificationState.f_Clear();
				DMibTestMark;
				co_await fUpdateTestApp({});
				DMibTestMark;
				co_await fTagApp("TestApp", {"TestTag"});
				DMibTestMark;
				co_await fTagApp("TestApp", {"TestTag2"});
				DMibTestMark;
				co_await fWaitForAllUpdated("TestApp");
				DMibTestMark;
				co_await fWaitForAllUpdated("TestApp2");

				DMibExpect(UpdateNotificationState.m_nMaxAppsInProgressPerAppManager, ==, 1u);

				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nSuccess.f_Load(), ==, nAppManagers);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nMaxInProgress, ==, 1u);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_MaxInStage[CAppManagerInterface::EUpdateStage_StopOldApp], ==, 1u);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_nSuccess.f_Load(), ==, nAppManagers);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_nMaxInProgress, >=, 1u);
			}
			{
				DMibTestPath("Independent Independent");
				co_await fSetUpdateType("TestApp", "Independent");
				DMibTestMark;
				co_await fSetUpdateType("TestApp2", "Independent");
				UpdateNotificationState.f_Clear();
				DMibTestMark;
				co_await fUpdateTestApp({});
				DMibTestMark;
				co_await fTagApp("TestApp", {"TestTag"});
				DMibTestMark;
				co_await fTagApp("TestApp", {"TestTag2"});
				DMibTestMark;
				co_await fWaitForAllUpdated("TestApp");
				DMibTestMark;
				co_await fWaitForAllUpdated("TestApp2");

				if (iVariant == 0)
					DMibExpect(UpdateNotificationState.m_nMaxAppsInProgressPerAppManager, ==, 2u);
				else
					DMibExpect(UpdateNotificationState.m_nMaxAppsInProgressPerAppManager, ==, 1u);

				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nSuccess.f_Load(), ==, nAppManagers);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp"].m_nMaxInProgress, >=, 1u);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_nSuccess.f_Load(), ==, nAppManagers);
				DMibExpect(UpdateNotificationState.m_Applications["TestApp2"].m_nMaxInProgress, >=, 1u);
			}
		}
		co_return {};
	};

	DMibTestSuite("Versions Published Before The Installed Version") -> TCFuture<void>
	{
		CAppManagerTestHelper::EOption Options
			= CAppManagerTestHelper::EOption_EnableVersionManager
			| CAppManagerTestHelper::EOption_DisablePatchMonitoring
			| CAppManagerTestHelper::EOption_DisableDiskMonitoring
			| CAppManagerTestHelper::EOption_DisableApplicationStatusSensors
			| CAppManagerTestHelper::EOption_DisableEncryptionStatusSensors
		;

		if (fg_TestReportFlags() & ETestReportFlag_EnableLogs)
			Options |= CAppManagerTestHelper::EOption_EnableOtherOutput;

		CAppManagerTestHelper AppManagerTestHelper("AppManagerVersionTimeTests", Options, gs_Timeout);
		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(1);

		auto &AppManagerInfo = *AppManagerTestHelper.m_pState->m_AppManagerInfos.f_FindAny();
		auto &Interface = AppManagerInfo.m_Interface;

		// Make the directory package newer by timestamp than every version the fixture publishes.
		CStr PackageDirectory = AppManagerTestHelper.f_RootDirectory() / "CopiedTimesPackage";
		CStr Platform = AppManagerTestHelper.m_pState->m_PackageInfo.m_VersionID.m_Platform;

		co_await
			(
				g_Dispatch / [PackageDirectory, Platform]() -> TCFuture<void>
				{
					co_await ECoroutineFlag_CaptureExceptions;

					CEJsonSorted VersionInfo;
					VersionInfo["Application"] = "CopiedTimes";
					VersionInfo["Version"] = "master/1.0.0";
					VersionInfo["Platform"] = Platform;

					CFile::fs_CreateDirectory(PackageDirectory);
					CFile::fs_WriteStringToFile(PackageDirectory / "CopiedTimesVersionInfo.json", VersionInfo.f_ToString());
					co_return {};
				}
			)
			.f_Timeout(gs_Timeout, "Timed out creating package")
		;

		auto AddResult = co_await AppManagerTestHelper.f_LaunchSimple
			(
				AppManagerInfo.m_RootDirectory / "AppManager"
				, {"--application-add", "--from-file", PackageDirectory, "--name", "CopiedTimes", "--auto-update=false", "--update-branches", "*"}
				, AppManagerInfo.m_RootDirectory
			)
			.f_Timeout(gs_Timeout, "Timed out adding application")
		;
		DMibAssert(AddResult.m_ExitCode, ==, 0u);

		auto fGetApplication = [&]() -> TCUnsafeFuture<CAppManagerInterface::CApplicationInfo>
			{
				auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(gs_Timeout, "Timed out enumerating applications");
				auto pApplication = Installed.f_FindEqual("CopiedTimes");
				if (!pApplication)
					co_return DMibErrorInstance("Application 'CopiedTimes' is not installed");

				co_return fg_Move(*pApplication);
			}
		;

		NTime::CTime InstalledTime = (co_await fGetApplication()).m_VersionInfo.m_Time;
		DMibAssertTrue(InstalledTime.f_IsValid());

		// The AppManager tells its change subscribers when it sees a new version of the application
		TCSharedPointer<CTestStateChanges> pChanges = fg_Construct();
		auto ChangeSubscription = co_await CAppManagerTestHelper::fs_SignalApplicationChanges(Interface, pChanges).f_Timeout(gs_Timeout, "Timed out subscribing to application changes");
		auto DestroyChangeSubscription = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto ToDestroy = fg_Move(ChangeSubscription);
					co_await ToDestroy->f_Destroy();
					co_return {};
				}
			)
		;

		auto fVersionID = [&](CStr const &_Branch, uint32 _Major, uint32 _Revision)
			{
				CVersionManager::CVersionIDAndPlatform VersionID;
				VersionID.m_VersionID.m_Branch = _Branch;
				VersionID.m_VersionID.m_Major = _Major;
				VersionID.m_VersionID.m_Revision = _Revision;
				VersionID.m_Platform = Platform;
				return VersionID;
			}
		;

		// Returns the version the AppManager wants once it saw the published version, also a rebuild of a published version ID
		auto fWantVersionAfterPublishingAt = [&]
			(CVersionManager::CVersionIDAndPlatform _VersionID, NTime::CTime _Time, uint32 _RetrySequence, CVersionManager::CStartUploadVersion::EFlag _Flags)
			-> TCUnsafeFuture<CAppManagerInterface::CVersionIDAndPlatform>
			{
				CVersionManager::CVersionInformation VersionInfo;
				VersionInfo.m_Time = _Time;
				VersionInfo.m_Configuration = "Release";
				VersionInfo.m_RetrySequence = _RetrySequence;

				auto &State = *AppManagerTestHelper.m_pState;
				co_await State.m_VersionManagerHelper.f_Upload(State.m_VersionManager, "CopiedTimes", _VersionID, VersionInfo, State.m_TestAppArchive, _Flags)
					.f_Timeout(gs_Timeout, "Timed out uploading version")
				;

				// The change subscription is in this process and its callback doesn't fail, so every change after the read wakes the wait
				NTime::CStopwatch Stopwatch{true};
				while (true)
				{
					umint Generation = pChanges->m_Generation;
					auto Application = co_await fGetApplication();
					if (Application.m_NewestUnconditionalVersion == _VersionID && Application.m_NewestUnconditionalVersionInfo.m_Time == _Time)
						co_return fg_Move(Application.m_WantVersion);

					if (!co_await pChanges->f_WaitForChange(Generation, gs_Timeout - Stopwatch.f_GetTime()))
						co_return DMibErrorInstance("Timed out waiting for the AppManager to see version '{}'"_f << _VersionID);
				}
			}
		;

		auto fWantVersionAfterPublishing = [&]
			(CVersionManager::CVersionIDAndPlatform _VersionID, fp64 _SecondsBeforeInstalled, uint32 _RetrySequence = 0) -> TCUnsafeFuture<CAppManagerInterface::CVersionIDAndPlatform>
			{
				co_return co_await fWantVersionAfterPublishingAt
					(
						_VersionID
						, InstalledTime - NTime::CTimeSpanConvert::fs_CreateSpanFromSeconds(_SecondsBeforeInstalled)
						, _RetrySequence
						, CVersionManager::CStartUploadVersion::EFlag_None
					)
				;
			}
		;

		{
			DMibTestPath("Same ID Published Earlier");
			auto WantVersion = co_await fWantVersionAfterPublishing(fVersionID("master", 1, 0), 60.0);
			DMibExpectFalse(WantVersion.f_IsValid());
		}

		{
			DMibTestPath("Other Branch Published Earlier");
			auto WantVersion = co_await fWantVersionAfterPublishing(fVersionID("release", 2, 0), 45.0);
			DMibExpectFalse(WantVersion.f_IsValid());
		}

		{
			DMibTestPath("Higher ID Published Earlier");
			auto HigherVersionID = fVersionID("master", 1, 1);
			auto WantVersion = co_await fWantVersionAfterPublishing(HigherVersionID, 30.0);
			DMibExpect(WantVersion, ==, HigherVersionID);
		}

		{
			DMibTestPath("Lower ID Published After Higher ID");
			auto WantVersion = co_await fWantVersionAfterPublishing(fVersionID("master", 0, 9), 10.0);
			DMibExpect(WantVersion, ==, fVersionID("master", 1, 1));
		}

		{
			DMibTestPath("Package Of A Retried Offer");
			auto RetriedVersionID = fVersionID("master", 1, 2);
			auto WantVersion = co_await fWantVersionAfterPublishing(RetriedVersionID, 5.0, 2);
			DMibExpect(WantVersion, ==, RetriedVersionID);

			CStr RetriedPackageDirectory = AppManagerTestHelper.f_RootDirectory() / "CopiedTimesRetriedPackage";
			co_await
				(
					g_Dispatch / [RetriedPackageDirectory, Platform]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "CopiedTimes";
						VersionInfo["Version"] = "master/1.0.2";
						VersionInfo["Platform"] = Platform;

						CFile::fs_CreateDirectory(RetriedPackageDirectory);
						CFile::fs_WriteStringToFile(RetriedPackageDirectory / "CopiedTimesVersionInfo.json", VersionInfo.f_ToString());
						co_return {};
					}
				)
				.f_Timeout(gs_Timeout, "Timed out creating package")
			;

			auto UpdateResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-update-from-file", "--name", "CopiedTimes", RetriedPackageDirectory}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(gs_Timeout, "Timed out updating application")
			;
			DMibAssert(UpdateResult.m_ExitCode, ==, 0u);

			auto Application = co_await fGetApplication();
			DMibExpect(Application.m_Version, ==, RetriedVersionID);
			DMibExpect(Application.m_VersionInfo.m_RetrySequence, ==, 2u);
		}

		{
			DMibTestPath("Rebuild Of The Installed ID Before A Lower ID");

			auto Application = co_await fGetApplication();
			DMibAssertTrue(Application.m_VersionInfo.m_Time.f_IsValid());

			auto fAfterInstalled = [&](fp64 _Seconds)
				{
					return Application.m_VersionInfo.m_Time + NTime::CTimeSpanConvert::fs_CreateSpanFromSeconds(_Seconds);
				}
			;

			auto RebuildWantVersion = co_await fWantVersionAfterPublishingAt(Application.m_Version, fAfterInstalled(5.0), 3, CVersionManager::CStartUploadVersion::EFlag_ForceOverwrite);
			DMibExpect(RebuildWantVersion, ==, Application.m_Version);

			// A lower ID published after the rebuild keeps the rebuild wanted
			auto WantVersion = co_await fWantVersionAfterPublishingAt(fVersionID("master", 0, 8), fAfterInstalled(10.0), 0, CVersionManager::CStartUploadVersion::EFlag_None);
			DMibExpect(WantVersion, ==, Application.m_Version);
		}

		{
			DMibTestPath("Package Without Version Info");

			CStr NoVersionInfoDirectory = AppManagerTestHelper.f_RootDirectory() / "CopiedTimesWithoutVersionInfo";
			co_await
				(
					g_Dispatch / [NoVersionInfoDirectory]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CFile::fs_CreateDirectory(NoVersionInfoDirectory);
						CFile::fs_WriteStringToFile(NoVersionInfoDirectory / "CopiedTimes", "Package without version info");
						co_return {};
					}
				)
				.f_Timeout(gs_Timeout, "Timed out creating package")
			;

			auto Before = co_await fGetApplication();

			auto AddWithoutVersionInfo = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-add", "--from-file", NoVersionInfoDirectory, "--name", "WithoutVersionInfo", "--auto-update=false"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(gs_Timeout, "Timed out adding application")
			;
			DMibExpect(AddWithoutVersionInfo.m_ExitCode, !=, 0u);
			DMibExpectTrue(AddWithoutVersionInfo.f_GetCombinedOut().f_Find("has no VersionInfo.json") >= 0);

			auto UpdateWithoutVersionInfo = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-update-from-file", "--name", "CopiedTimes", NoVersionInfoDirectory}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(gs_Timeout, "Timed out updating application")
			;
			DMibExpect(UpdateWithoutVersionInfo.m_ExitCode, !=, 0u);
			DMibExpectTrue(UpdateWithoutVersionInfo.f_GetCombinedOut().f_Find("has no VersionInfo.json") >= 0);

			auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(gs_Timeout, "Timed out enumerating applications");
			DMibExpectTrue(Installed.f_FindEqual("WithoutVersionInfo") == nullptr);

			auto After = co_await fGetApplication();
			DMibExpect(After.m_Version, ==, Before.m_Version);
			DMibExpect(After.m_VersionInfo.m_Time, ==, Before.m_VersionInfo.m_Time);
		}

		auto RemoveResult = co_await AppManagerTestHelper.f_LaunchSimple
			(
				AppManagerInfo.m_RootDirectory / "AppManager"
				, {"--application-remove", "CopiedTimes"}
				, AppManagerInfo.m_RootDirectory
			)
			.f_Timeout(gs_Timeout, "Timed out removing application")
		;
		DMibExpect(RemoveResult.m_ExitCode, ==, 0u);

		co_return {};
	};

	DMibTestSuite("Update Run-As User Password")
	{
		CStrSecure const SuppliedPassword = "SuppliedPassword";
		CStrSecure const ApplicationPassword = "ApplicationPassword";
		CStrSecure const GeneratedPassword = "GeneratedPassword";

		{
			DMibTestPath("Missing Account Shares A Generated Password");

			TCMap<CStr, CStrSecure> GeneratedPasswords;
			CStrSecure Password = fg_AppManager_UpdateRunAsUserPassword("NewUser", false, {}, {}, GeneratedPasswords);
			DMibExpectFalse(Password.f_IsEmpty());

			auto *pGenerated = GeneratedPasswords.f_FindEqual("NewUser");
			DMibAssertTrue(pGenerated != nullptr);
			DMibExpect(*pGenerated, ==, Password);

			DMibExpect(fg_AppManager_UpdateRunAsUserPassword("NewUser", false, {}, {}, GeneratedPasswords), ==, Password);
			DMibExpect(fg_AppManager_UpdateRunAsUserPassword("NewUser", true, {}, {}, GeneratedPasswords), ==, Password);
		}

		{
			DMibTestPath("Missing Account Of An Application");

			TCMap<CStr, CStrSecure> GeneratedPasswords;
			GeneratedPasswords["User"] = GeneratedPassword;
			DMibExpect(fg_AppManager_UpdateRunAsUserPassword("User", false, {}, ApplicationPassword, GeneratedPasswords), ==, ApplicationPassword);
		}

		{
			DMibTestPath("Existing Account With Supplied Password");

			TCMap<CStr, CStrSecure> GeneratedPasswords;
			GeneratedPasswords["User"] = GeneratedPassword;
			DMibExpect(fg_AppManager_UpdateRunAsUserPassword("User", true, SuppliedPassword, ApplicationPassword, GeneratedPasswords), ==, SuppliedPassword);
			DMibExpectTrue(GeneratedPasswords.f_FindEqual("User") == nullptr);
		}

		{
			DMibTestPath("New Account With Supplied Password Replaces A Stale Generated Password");

			// An update that generated a password was cancelled before it created the account, and the next one created it with a supplied
			// password, so a retry without a password doesn't take the generated one
			TCMap<CStr, CStrSecure> GeneratedPasswords;
			GeneratedPasswords["NewUser"] = GeneratedPassword;
			DMibExpect(fg_AppManager_UpdateRunAsUserPassword("NewUser", false, SuppliedPassword, {}, GeneratedPasswords), ==, SuppliedPassword);
			DMibExpectTrue(GeneratedPasswords.f_FindEqual("NewUser") == nullptr);
			DMibExpect(fg_AppManager_UpdateRunAsUserPassword("NewUser", true, {}, {}, GeneratedPasswords), ==, CStrSecure());
		}

		{
			DMibTestPath("New Account With Supplied Password");

			TCMap<CStr, CStrSecure> GeneratedPasswords;
			DMibExpect(fg_AppManager_UpdateRunAsUserPassword("NewUser", false, SuppliedPassword, {}, GeneratedPasswords), ==, SuppliedPassword);
			DMibExpectTrue(GeneratedPasswords.f_IsEmpty());
		}

		{
			DMibTestPath("Existing Account Of An Application Replaces A Stale Generated Password");

			TCMap<CStr, CStrSecure> GeneratedPasswords;
			GeneratedPasswords["User"] = GeneratedPassword;
			DMibExpect(fg_AppManager_UpdateRunAsUserPassword("User", true, {}, ApplicationPassword, GeneratedPasswords), ==, ApplicationPassword);
			DMibExpectTrue(GeneratedPasswords.f_FindEqual("User") == nullptr);
			DMibExpect(fg_AppManager_UpdateRunAsUserPassword("User", true, {}, {}, GeneratedPasswords), ==, CStrSecure());
		}

		{
			DMibTestPath("Existing Account Created By Another Update");

			TCMap<CStr, CStrSecure> GeneratedPasswords;
			GeneratedPasswords["User"] = GeneratedPassword;
			DMibExpect(fg_AppManager_UpdateRunAsUserPassword("User", true, {}, {}, GeneratedPasswords), ==, GeneratedPassword);
		}

		{
			DMibTestPath("Existing Account Without Password");

			TCMap<CStr, CStrSecure> GeneratedPasswords;
			GeneratedPasswords["OtherUser"] = GeneratedPassword;
			DMibExpect(fg_AppManager_UpdateRunAsUserPassword("User", true, {}, {}, GeneratedPasswords), ==, CStrSecure());
		}
	};

	DMibTestSuite("Update Notifications In Order") -> TCFuture<void>
	{
		CAppManagerTestHelper::EOption Options
			= CAppManagerTestHelper::EOption_EnableVersionManager
			| CAppManagerTestHelper::EOption_DisablePatchMonitoring
			| CAppManagerTestHelper::EOption_DisableDiskMonitoring
			| CAppManagerTestHelper::EOption_DisableApplicationStatusSensors
			| CAppManagerTestHelper::EOption_DisableEncryptionStatusSensors
		;

		if (fg_TestReportFlags() & ETestReportFlag_EnableLogs)
			Options |= CAppManagerTestHelper::EOption_EnableOtherOutput;

		CAppManagerTestHelper AppManagerTestHelper("AppManagerNotificationOrderTests", Options, gs_Timeout);
		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		// The update stops waiting for a notification that a subscriber doesn't handle within this timeout, so the held callbacks pass it
		fp64 UpdateNotificationTimeout = 0.25;
		AppManagerTestHelper.m_pState->m_ExtraAppManagerParams.f_Insert("--update-notification-timeout={}"_f << UpdateNotificationTimeout);

		co_await AppManagerTestHelper.f_Setup(1);

		auto &State = *AppManagerTestHelper.m_pState;
		auto &AppManagerInfo = *State.m_AppManagerInfos.f_FindAny();

		TCSharedPointer<CTestStateChanges> pChanges = fg_Construct();

		// The update doesn't wait for the subscriber that doesn't wait for its notifications, and waits at most the timeout for the one that does
		TCSharedPointer<CHeldSubscriber> pNonWaiting = fg_Construct(pChanges);
		TCSharedPointer<CHeldSubscriber> pWaiting = fg_Construct(pChanges);
		auto ReleaseHeld = g_OnScopeExit / [pNonWaiting, pWaiting]
			{
				fg_ReleaseHeldSubscriber(pNonWaiting);
				fg_ReleaseHeldSubscriber(pWaiting);
			}
		;

		TCActorSubscriptionWithID<> NonWaitingSubscription = co_await AppManagerInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
			(
				CAppManagerInterface::CSubscribeUpdateNotifications
				{
					.m_fOnNotification = fg_HeldSubscriberCallback(pNonWaiting)
					, .m_bWaitForNotification = false
				}
			)
			.f_Timeout(gs_Timeout, "Timed out subscribing to update notifications")
		;
		auto DestroyNonWaitingSubscription = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto ToDestroy = fg_Move(NonWaitingSubscription);
					co_await ToDestroy->f_Destroy();
					co_return {};
				}
			)
		;

		TCActorSubscriptionWithID<> WaitingSubscription = co_await AppManagerInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
			(
				CAppManagerInterface::CSubscribeUpdateNotifications
				{
					.m_fOnNotification = fg_HeldSubscriberCallback(pWaiting)
				}
			)
			.f_Timeout(gs_Timeout, "Timed out subscribing to update notifications")
		;
		auto DestroyWaitingSubscription = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto ToDestroy = fg_Move(WaitingSubscription);
					co_await ToDestroy->f_Destroy();
					co_return {};
				}
			)
		;

		// The subscriber that waits for its notifications and isn't held sees when the update moves on
		TCSharedPointer<TCVector<CAppManagerInterface::CUpdateNotification>> pObserverNotifications = fg_Construct();
		TCActorSubscriptionWithID<> ObserverSubscription = co_await AppManagerInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
			(
				CAppManagerInterface::CSubscribeUpdateNotifications
				{
					.m_fOnNotification = g_ActorFunctor / [pObserverNotifications, pChanges](CAppManagerInterface::CUpdateNotification _Notification) -> TCFuture<void>
					{
						pObserverNotifications->f_Insert(fg_Move(_Notification));
						pChanges->f_Changed();
						co_return {};
					}
				}
			)
			.f_Timeout(gs_Timeout, "Timed out subscribing to update notifications")
		;
		auto DestroyObserverSubscription = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto ToDestroy = fg_Move(ObserverSubscription);
					co_await ToDestroy->f_Destroy();
					co_return {};
				}
			)
		;

		// The subscriber unsubscribes from the callback of its first notification of TestApp, as a subscriber that stops once it got the event it
		// waited for
		struct CSelfUnsubscribingSubscriber
		{
			TCActorSubscriptionWithID<> m_Subscription;
			CStr m_Error;
			bool m_bUnsubscribing = false;
			bool m_bUnsubscribed = false;
		};

		TCSharedPointer<CSelfUnsubscribingSubscriber> pSelfUnsubscribing = fg_Construct();

		pSelfUnsubscribing->m_Subscription = co_await AppManagerInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
			(
				CAppManagerInterface::CSubscribeUpdateNotifications
				{
					.m_fOnNotification = g_ActorFunctor / [pSelfUnsubscribing, pChanges](CAppManagerInterface::CUpdateNotification _Notification) -> TCFuture<void>
					{
						// Unsubscribing destroys this functor, so its state is copied before the coroutine suspends
						auto pState = pSelfUnsubscribing;
						auto pStateChanges = pChanges;
						if (pState->m_bUnsubscribing || _Notification.m_Application != "TestApp")
							co_return {};

						pState->m_bUnsubscribing = true;
						auto ToDestroy = fg_Move(pState->m_Subscription);

						// The AppManager calls back again only after this callback returns, so the unsubscription must not wait for that
						auto Result = co_await ToDestroy->f_Destroy().f_Timeout(30.0, "Timed out unsubscribing from the callback").f_Wrap();
						if (!Result)
							pState->m_Error = Result.f_GetExceptionStr();
						pState->m_bUnsubscribed = true;
						pStateChanges->f_Changed();

						co_return {};
					}
					, .m_bWaitForNotification = false
				}
			)
			.f_Timeout(gs_Timeout, "Timed out subscribing to update notifications")
		;
		auto DestroySelfUnsubscribingSubscription = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto ToDestroy = fg_Move(pSelfUnsubscribing->m_Subscription);
					if (ToDestroy)
						co_await ToDestroy->f_Destroy();
					co_return {};
				}
			)
		;

		auto &PackageInfo = State.m_PackageInfo;
		++PackageInfo.m_VersionID.m_VersionID.m_Revision;
		co_await
			(
				g_Dispatch / [=, VersionManagerHelper = State.m_VersionManagerHelper, VersionManager = State.m_VersionManager, TestAppArchive = State.m_TestAppArchive]() -> TCFuture<void>
				{
					co_await VersionManagerHelper.f_Upload(VersionManager, "TestApp", PackageInfo.m_VersionID, PackageInfo.m_VersionInfo, TestAppArchive);
					co_return {};
				}
			)
			.f_Timeout(gs_Timeout, "Timed out uploading test app")
		;
		auto VersionID = PackageInfo.m_VersionID.m_VersionID;

		{
			DMibTestPath("Update deadline");

			co_await pChanges->f_WaitFor
				(
					"the held callbacks"
					, gs_Timeout
					, [&]
					{
						return pNonWaiting->m_bHeld && pWaiting->m_bHeld;
					}
				)
			;

			DMibAssert(pWaiting->m_Notifications.f_GetLen(), ==, 1);
			auto HeldNotification = pWaiting->m_Notifications[0];
			uint64 HeldSequence = HeldNotification.m_UniqueSequence;

			// The update stops waiting for the held subscriber after the timeout, so the subscriber that isn't held gets the notification of
			// the next stage while the held one still handles its first. The update times its stages when it starts them, before it waits for
			// the subscribers, so the time between the stages covers the wait however late the subscribers get their notifications.
			TCOptional<fp64> NextStageTime;
			co_await pChanges->f_WaitFor
				(
					"the update to move on without the held subscriber"
					, gs_Timeout
					, [&]
					{
						for (auto &Notification : *pObserverNotifications)
						{
							if
							(
								Notification.m_Application == "TestApp"
								&& Notification.m_VersionID.m_VersionID == VersionID
								&& Notification.m_UniqueSequence > HeldSequence
								&& Notification.m_Stage != HeldNotification.m_Stage
							)
							{
								NextStageTime = Notification.m_UpdateTime;
								return true;
							}
						}
						return false;
					}
				)
			;
			DMibAssertTrue(NextStageTime);
			DMibExpect(*NextStageTime - HeldNotification.m_UpdateTime, >=, UpdateNotificationTimeout * 0.9);

			umint nHeldNotifications = pWaiting->m_Notifications.f_GetLen();
			DMibExpect(nHeldNotifications, ==, 1);
		}
		{
			DMibTestPath("One at a time");

			// The update stops waiting for each of the notifications that queue behind the held ones, so it finishes while the held callbacks
			// still keep the turns of their subscribers. The notifications that the update sent to them were sent before it sent its last one
			// to the subscriber that sees it finish.
			co_await pChanges->f_WaitFor
				(
					"the update to finish while the callbacks are held"
					, gs_Timeout
					, [&]
					{
						return fg_UpdateFinished(*pObserverNotifications, VersionID);
					}
				)
			;

			DMibExpect(pNonWaiting->m_Notifications.f_GetLen(), ==, 1);
			DMibExpect(pNonWaiting->m_nMaxHandling, ==, 1);
			DMibExpect(pWaiting->m_Notifications.f_GetLen(), ==, 1);
			DMibExpect(pWaiting->m_nMaxHandling, ==, 1);
		}
		{
			DMibTestPath("In sequence order");

			fg_ReleaseHeldSubscriber(pNonWaiting);
			fg_ReleaseHeldSubscriber(pWaiting);

			auto ObserverSequences = fg_UpdateSequences(*pObserverNotifications, VersionID);
			co_await pChanges->f_WaitFor
				(
					"the held subscribers to get the notifications"
					, gs_Timeout
					, [&]
					{
						return fg_UpdateSequences(pNonWaiting->m_Notifications, VersionID).f_GetLen() >= ObserverSequences.f_GetLen()
							&& fg_UpdateSequences(pWaiting->m_Notifications, VersionID).f_GetLen() >= ObserverSequences.f_GetLen()
						;
					}
				)
			;

			for (auto &pHeld : TCVector<TCSharedPointer<CHeldSubscriber>>{pNonWaiting, pWaiting})
			{
				DMibTestPath(pHeld == pWaiting ? "Waiting" : "Not waiting");

				DMibExpect(fg_UpdateSequences(pHeld->m_Notifications, VersionID), ==, ObserverSequences);
				DMibExpect(pHeld->m_nMaxHandling, ==, 1);

				bool bIncreasing = true;
				for (umint iNotification = 1; iNotification < pHeld->m_Notifications.f_GetLen(); ++iNotification)
				{
					if (pHeld->m_Notifications[iNotification].m_UniqueSequence <= pHeld->m_Notifications[iNotification - 1].m_UniqueSequence)
						bIncreasing = false;
				}
				DMibExpectTrue(bIncreasing);
			}
		}
		{
			DMibTestPath("Unsubscribe from a callback");

			co_await pChanges->f_WaitFor
				(
					"the subscriber to unsubscribe from its callback"
					, gs_Timeout
					, [&]
					{
						return pSelfUnsubscribing->m_bUnsubscribed;
					}
				)
			;
			DMibExpect(pSelfUnsubscribing->m_Error, ==, CStr());
		}

		co_return {};
	};

	DMibTestSuite("Update Notifications Of Held Subscribers") -> TCFuture<void>
	{
		CAppManagerTestHelper::EOption Options
			= CAppManagerTestHelper::EOption_EnableVersionManager
			| CAppManagerTestHelper::EOption_DisablePatchMonitoring
			| CAppManagerTestHelper::EOption_DisableDiskMonitoring
			| CAppManagerTestHelper::EOption_DisableApplicationStatusSensors
			| CAppManagerTestHelper::EOption_DisableEncryptionStatusSensors
		;

		if (fg_TestReportFlags() & ETestReportFlag_EnableLogs)
			Options |= CAppManagerTestHelper::EOption_EnableOtherOutput;

		// The update waits for a subscriber that waits for its notifications for the default minute, so an update that moves on before it
		// didn't wait for the held subscriber
		CAppManagerTestHelper AppManagerTestHelper("AppManagerHeldNotificationTests", Options, gs_Timeout);
		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(1);

		auto &State = *AppManagerTestHelper.m_pState;
		auto &AppManagerInfo = *State.m_AppManagerInfos.f_FindAny();

		TCSharedPointer<CTestStateChanges> pChanges = fg_Construct();

		// The subscriber that waits for its notifications and isn't held sees when the update moves on
		TCSharedPointer<TCVector<CAppManagerInterface::CUpdateNotification>> pObserverNotifications = fg_Construct();
		TCActorSubscriptionWithID<> ObserverSubscription = co_await AppManagerInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
			(
				CAppManagerInterface::CSubscribeUpdateNotifications
				{
					.m_fOnNotification = g_ActorFunctor / [pObserverNotifications, pChanges](CAppManagerInterface::CUpdateNotification _Notification) -> TCFuture<void>
					{
						pObserverNotifications->f_Insert(fg_Move(_Notification));
						pChanges->f_Changed();
						co_return {};
					}
				}
			)
			.f_Timeout(gs_Timeout, "Timed out subscribing to update notifications")
		;
		auto DestroyObserverSubscription = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto ToDestroy = fg_Move(ObserverSubscription);
					if (ToDestroy)
						co_await ToDestroy->f_Destroy();
					co_return {};
				}
			)
		;

		auto fUploadVersion = [&]() -> TCUnsafeFuture<CVersionManager::CVersionID>
			{
				auto &PackageInfo = State.m_PackageInfo;
				++PackageInfo.m_VersionID.m_VersionID.m_Revision;
				co_await
					(
						g_Dispatch / [=, VersionManagerHelper = State.m_VersionManagerHelper, VersionManager = State.m_VersionManager, TestAppArchive = State.m_TestAppArchive]
						() -> TCFuture<void>
						{
							co_await VersionManagerHelper.f_Upload(VersionManager, "TestApp", PackageInfo.m_VersionID, PackageInfo.m_VersionInfo, TestAppArchive);
							co_return {};
						}
					)
					.f_Timeout(gs_Timeout, "Timed out uploading test app")
				;

				co_return PackageInfo.m_VersionID.m_VersionID;
			}
		;

		{
			DMibTestPath("Held subscriber that doesn't wait");

			// Only the subscriber that doesn't wait for its notifications is held, so the update moves on well before the minute that it waits for
			// a subscriber that does
			TCSharedPointer<CHeldSubscriber> pNonWaiting = fg_Construct(pChanges);
			auto ReleaseNonWaiting = g_OnScopeExit / [pNonWaiting]
				{
					fg_ReleaseHeldSubscriber(pNonWaiting);
				}
			;

			TCActorSubscriptionWithID<> NonWaitingSubscription = co_await AppManagerInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
				(
					CAppManagerInterface::CSubscribeUpdateNotifications
					{
						.m_fOnNotification = fg_HeldSubscriberCallback(pNonWaiting)
						, .m_bWaitForNotification = false
					}
				)
				.f_Timeout(gs_Timeout, "Timed out subscribing to update notifications")
			;
			auto DestroyNonWaitingSubscription = co_await fg_AsyncDestroy
				(
					[&]() -> TCFuture<void>
					{
						auto ToDestroy = fg_Move(NonWaitingSubscription);
						co_await ToDestroy->f_Destroy();
						co_return {};
					}
				)
			;

			auto HeldVersionID = co_await fUploadVersion();

			co_await pChanges->f_WaitFor
				(
					"the held callback"
					, gs_Timeout
					, [&]
					{
						return pNonWaiting->m_bHeld;
					}
				)
			;

			uint64 HeldSequence = pNonWaiting->m_Notifications.f_GetLast().m_UniqueSequence;
			co_await pChanges->f_WaitFor
				(
					"the update to move on without the held subscriber"
					, gs_Timeout
					, [&]
					{
						return fg_SequenceAfter(*pObserverNotifications, HeldVersionID, HeldSequence);
					}
				)
			;
			DMibExpect(pNonWaiting->m_HeldStopwatch.f_GetTime(), <, 30.0);

			fg_ReleaseHeldSubscriber(pNonWaiting);

			co_await pChanges->f_WaitFor
				(
					"the update to finish"
					, gs_Timeout
					, [&]
					{
						return fg_UpdateFinished(*pObserverNotifications, HeldVersionID);
					}
				)
			;
		}
		{
			DMibTestPath("Unsubscribe while a callback is held");

			// A subscriber that waits for its notifications unsubscribes while its callback is held, so the update moves on well before the minute
			// that it waits for the callback
			TCSharedPointer<CHeldSubscriber> pUnsubscribing = fg_Construct(pChanges);
			auto ReleaseUnsubscribing = g_OnScopeExit / [pUnsubscribing]
				{
					fg_ReleaseHeldSubscriber(pUnsubscribing);
				}
			;

			TCActorSubscriptionWithID<> UnsubscribingSubscription = co_await AppManagerInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
				(
					CAppManagerInterface::CSubscribeUpdateNotifications
					{
						.m_fOnNotification = fg_HeldSubscriberCallback(pUnsubscribing)
					}
				)
				.f_Timeout(gs_Timeout, "Timed out subscribing to update notifications")
			;
			auto DestroyUnsubscribingSubscription = co_await fg_AsyncDestroy
				(
					[&]() -> TCFuture<void>
					{
						auto ToDestroy = fg_Move(UnsubscribingSubscription);
						if (ToDestroy)
							co_await ToDestroy->f_Destroy();
						co_return {};
					}
				)
			;

			auto HeldVersionID = co_await fUploadVersion();

			co_await pChanges->f_WaitFor
				(
					"the held callback"
					, gs_Timeout
					, [&]
					{
						return pUnsubscribing->m_bHeld;
					}
				)
			;

			{
				auto ToDestroy = fg_Move(UnsubscribingSubscription);
				co_await ToDestroy->f_Destroy().f_Timeout(gs_Timeout, "Timed out unsubscribing while the callback is held");
			}

			uint64 HeldSequence = pUnsubscribing->m_Notifications.f_GetLast().m_UniqueSequence;
			co_await pChanges->f_WaitFor
				(
					"the update to move on without the unsubscribed subscriber"
					, gs_Timeout
					, [&]
					{
						return fg_SequenceAfter(*pObserverNotifications, HeldVersionID, HeldSequence);
					}
				)
			;
			DMibExpect(pUnsubscribing->m_HeldStopwatch.f_GetTime(), <, 30.0);

			fg_ReleaseHeldSubscriber(pUnsubscribing);

			co_await pChanges->f_WaitFor
				(
					"the update to finish"
					, gs_Timeout
					, [&]
					{
						return fg_UpdateFinished(*pObserverNotifications, HeldVersionID);
					}
				)
			;

			DMibExpect(pUnsubscribing->m_Notifications.f_GetLen(), ==, 1);
		}
		{
			DMibTestPath("Shutdown while a callback is held");

			// The update waits for a subscriber that waits for its notifications for the default minute, and the notification of its
			// cancellation would wait for another, so a shutdown that ends well before that didn't wait for the held subscriber
			TCSharedPointer<CHeldSubscriber> pHeld = fg_Construct(pChanges);
			auto ReleaseHeld = g_OnScopeExit / [pHeld]
				{
					fg_ReleaseHeldSubscriber(pHeld);
				}
			;

			TCActorSubscriptionWithID<> HeldSubscription = co_await AppManagerInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
				(
					CAppManagerInterface::CSubscribeUpdateNotifications
					{
						.m_fOnNotification = fg_HeldSubscriberCallback(pHeld)
					}
				)
				.f_Timeout(gs_Timeout, "Timed out subscribing to update notifications")
			;

			co_await fUploadVersion();

			co_await pChanges->f_WaitFor
				(
					"the held callback"
					, gs_Timeout
					, [&]
					{
						return pHeld->m_bHeld;
					}
				)
			;

			NTime::CStopwatch Stopwatch(true);
			co_await AppManagerInfo.m_Launch->f_Destroy().f_Timeout(gs_Timeout, "Timed out stopping the AppManager");
			AppManagerInfo.m_Launch.f_Clear();
			DMibExpect(Stopwatch.f_GetTime(), <, 30.0);

			// The subscriptions ended with the AppManager
			HeldSubscription.f_Clear();
			ObserverSubscription.f_Clear();
		}

		co_return {};
	};

	DMibTestSuite("Shutdown During Post-Launch Notification") -> TCFuture<void>
	{
		// The update launched its new build when shutdown starts, so it finishes its post-launch stage instead of being cancelled, without
		// waiting for the held subscriber
		auto [HeldVersionID, Application] = co_await fg_ShutdownDuringUpdateNotification("AppManagerPostLaunchShutdownTests", CAppManagerInterface::EUpdateStage_PostLaunch);

		auto *pFinished = Application.f_GetMember("LastInstalledVersionFinished", EJsonType_Object);
		DMibAssertTrue(pFinished != nullptr);
		DMibExpect(CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pFinished).m_VersionID, ==, HeldVersionID);

		auto *pError = Application.f_GetMember("LastTriedInstalledVersionError", EJsonType_String);
		DMibExpectTrue(!pError || pError->f_String().f_IsEmpty());

		co_return {};
	};

	DMibTestSuite("Shutdown During Start-New-App Notification") -> TCFuture<void>
	{
		// The update saved its state when shutdown starts, so it ends without launching the new build, which launches at the next start
		auto [HeldVersionID, Application] = co_await fg_ShutdownDuringUpdateNotification("AppManagerStartNewAppShutdownTests", CAppManagerInterface::EUpdateStage_StartNewApp);

		auto *pInstalled = Application.f_GetMember("LastInstalledVersion", EJsonType_Object);
		DMibAssertTrue(pInstalled != nullptr);
		DMibExpect(CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pInstalled).m_VersionID, ==, HeldVersionID);

		auto *pMigrated = Application.f_GetMember("LastMigratedVersion", EJsonType_Object);
		DMibAssertTrue(pMigrated != nullptr);
		DMibExpect(CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pMigrated).m_VersionID, ==, HeldVersionID);

		auto *pFinished = Application.f_GetMember("LastInstalledVersionFinished", EJsonType_Object);
		DMibAssertTrue(pFinished != nullptr);
		DMibExpect(CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pFinished).m_VersionID, !=, HeldVersionID);

		auto *pError = Application.f_GetMember("LastTriedInstalledVersionError", EJsonType_String);
		DMibAssertTrue(pError != nullptr);
		DMibExpectTrue(pError->f_String().f_Find("Application stopped") >= 0);

		auto *pPreventLaunch = Application.f_GetMember("PreventLaunchUpdate", EJsonType_Boolean);
		DMibExpectTrue(!pPreventLaunch || !pPreventLaunch->f_Boolean());

		co_return {};
	};

	DMibTestSuite("Shutdown During Save-State Notification") -> TCFuture<void>
	{
		// The update replaced the files of the application when shutdown starts, so it saves its state and migration without waiting for the
		// held subscriber, and the application launches with the new build at the next start
		auto [HeldVersionID, Application] = co_await fg_ShutdownDuringUpdateNotification("AppManagerSaveStateShutdownTests", CAppManagerInterface::EUpdateStage_SaveApplicationState);

		auto *pInstalled = Application.f_GetMember("LastInstalledVersion", EJsonType_Object);
		DMibAssertTrue(pInstalled != nullptr);
		DMibExpect(CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pInstalled).m_VersionID, ==, HeldVersionID);

		auto *pMigrated = Application.f_GetMember("LastMigratedVersion", EJsonType_Object);
		DMibAssertTrue(pMigrated != nullptr);
		DMibExpect(CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pMigrated).m_VersionID, ==, HeldVersionID);

		auto *pPreventLaunch = Application.f_GetMember("PreventLaunchUpdate", EJsonType_Boolean);
		DMibExpectTrue(!pPreventLaunch || !pPreventLaunch->f_Boolean());

		co_return {};
	};
}

DMibTestRegister(CAppManager_General_Tests, Malterlib::Cloud);
