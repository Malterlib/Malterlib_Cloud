// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Test_Malterlib_Cloud_AppManager.h"
#include "../Apps/AppManager/Source/Malterlib_Cloud_App_AppManager_CoordinationInterface.h"

#ifdef DPlatformFamily_Windows
#	include <Windows.h>
#endif

static fp64 gs_Timeout = 120.0 * NMib::NTest::gc_TimeoutMultiplier;

namespace
{
	using CCoordinationInterface = NMib::NCloud::NAppManager::CAppManagerCoordinationInterface;

	struct CFakeCoordinationPeer : public CCoordinationInterface
	{
		CFakeCoordinationPeer(CStr const &_Group, CStr const &_Application, TCSet<CStr> const &_KnownHosts);

		TCFuture<void> f_RemoveKnownHost(CStr _Group, CStr _Application, CStr _HostID) override;
		TCFuture<bool> f_HasKnownHost(CStr _Group, CStr _Application, CStr _HostID) override;
		auto f_SubscribeToAppChanges(TCActorFunctorWithID<TCFuture<void> (TCVector<CAppChange> _Changes, bool _bInitial)> _fOnChange) -> TCFuture<TCActorSubscriptionWithID<>> override;

		TCFuture<void> f_SetIgnoreRemovals(bool _bIgnore);
		TCFuture<void> f_WaitForSubscribed();

	protected:
		TCFuture<void> fp_Destroy() override;

	private:
		CAppChange fp_KnownHostsChange(TCSet<CStr> const &_KnownHosts, bool _bAdd) const;
		bool fp_Matches(CStr const &_Group, CStr const &_Application) const;

		CStr mp_Group;
		CStr mp_Application;
		TCSet<CStr> mp_KnownHosts;
		TCActorFunctor<TCFuture<void> (TCVector<CAppChange> _Changes, bool _bInitial)> mp_fOnChange;
		TCVector<TCPromise<void>> mp_OnSubscribed;
		bool mp_bIgnoreRemovals = false;
	};

	CFakeCoordinationPeer::CFakeCoordinationPeer(CStr const &_Group, CStr const &_Application, TCSet<CStr> const &_KnownHosts)
		: mp_Group(_Group)
		, mp_Application(_Application)
		, mp_KnownHosts(_KnownHosts)
	{
	}

	TCFuture<void> CFakeCoordinationPeer::f_RemoveKnownHost(CStr _Group, CStr _Application, CStr _HostID)
	{
		if (mp_bIgnoreRemovals || !fp_Matches(_Group, _Application))
			co_return {};
		if (!mp_KnownHosts.f_Remove(_HostID) || !mp_fOnChange)
			co_return {};

		TCVector<CAppChange> Changes;
		Changes.f_Insert(fp_KnownHostsChange(TCSet<CStr>{_HostID}, false));
		co_await mp_fOnChange(fg_Move(Changes), false);

		co_return {};
	}

	TCFuture<bool> CFakeCoordinationPeer::f_HasKnownHost(CStr _Group, CStr _Application, CStr _HostID)
	{
		co_return fp_Matches(_Group, _Application) && mp_KnownHosts.f_FindEqual(_HostID);
	}

	auto CFakeCoordinationPeer::f_SubscribeToAppChanges(TCActorFunctorWithID<TCFuture<void> (TCVector<CAppChange> _Changes, bool _bInitial)> _fOnChange)
		-> TCFuture<TCActorSubscriptionWithID<>>
	{
		mp_fOnChange = fg_Move(_fOnChange);

		TCVector<CAppChange> Changes;
		if (!mp_KnownHosts.f_IsEmpty())
			Changes.f_Insert(fp_KnownHostsChange(mp_KnownHosts, true));
		co_await mp_fOnChange(fg_Move(Changes), true);

		auto OnSubscribed = fg_Move(mp_OnSubscribed);
		for (auto &Promise : OnSubscribed)
			Promise.f_SetResult();

		co_return g_ActorSubscription / [this]() -> TCFuture<void>
			{
				if (mp_fOnChange)
					co_await fg_Move(mp_fOnChange).f_Destroy();

				co_return {};
			}
		;
	}

	TCFuture<void> CFakeCoordinationPeer::f_SetIgnoreRemovals(bool _bIgnore)
	{
		mp_bIgnoreRemovals = _bIgnore;

		co_return {};
	}

	// Wait for initial delivery if the subscription callback has not yet been registered. Once registered, the callback can still be
	// delivering the initial state.
	TCFuture<void> CFakeCoordinationPeer::f_WaitForSubscribed()
	{
		if (!mp_fOnChange)
			co_await mp_OnSubscribed.f_Insert().f_Future();

		co_return {};
	}

	TCFuture<void> CFakeCoordinationPeer::fp_Destroy()
	{
		auto OnSubscribed = fg_Move(mp_OnSubscribed);
		for (auto &Promise : OnSubscribed)
			Promise.f_SetException(DMibErrorInstance("The fake AppManager was destroyed"));

		if (mp_fOnChange)
			co_await fg_Move(mp_fOnChange).f_Destroy();

		co_return {};
	}

	bool CFakeCoordinationPeer::fp_Matches(CStr const &_Group, CStr const &_Application) const
	{
		return (_Group.f_IsEmpty() || _Group == mp_Group) && (_Application.f_IsEmpty() || _Application == mp_Application);
	}

	auto CFakeCoordinationPeer::fp_KnownHostsChange(TCSet<CStr> const &_KnownHosts, bool _bAdd) const -> CAppChange
	{
		CAppChange Change;
		if (_bAdd)
		{
			auto &AddKnownHosts = Change.f_Set<EAppChange_AddKnownHosts>();
			AddKnownHosts.m_Group = mp_Group;
			AddKnownHosts.m_VersionManagerApplication = mp_Application;
			AddKnownHosts.m_KnownHosts = _KnownHosts;
		}
		else
		{
			auto &RemoveKnownHosts = Change.f_Set<EAppChange_RemoveKnownHosts>();
			RemoveKnownHosts.m_Group = mp_Group;
			RemoveKnownHosts.m_VersionManagerApplication = mp_Application;
			RemoveKnownHosts.m_KnownHosts = _KnownHosts;
		}

		return Change;
	}
}

static constexpr ch8 const gc_FailingPreUpdateScript[] =
	{
#embed "Test_Malterlib_Cloud_AppManager_General_FailingPreUpdate.sh"
		, '\0'
	}
;

struct CAppManager_General_Tests : public NMib::NTest::CTest
{
	enum class EKnownHostsAfterReconnectCases
	{
		mc_CoordinatedUpdate
		, mc_Agreement
	};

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
	TCFuture<void> f_TestKnownHostsAfterReconnect(EKnownHostsAfterReconnectCases _Cases);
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

#ifndef DPlatformFamily_Windows
	enum class EEndUpdateScript
	{
		mc_Shutdown
		, mc_ForcedRemoval
		, mc_ForcedParentRemoval
	};

	auto fg_EndDuringUpdateScript(CStr _HelperName, bool _bPostUpdate, EEndUpdateScript _End = EEndUpdateScript::mc_Shutdown) -> TCFuture<TCTuple<CVersionManager::CVersionID, CEJsonSorted>>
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

		CStr ApplicationName = "TestApp";
		CStr RemoveName = "TestApp";
		if (_End == EEndUpdateScript::mc_ForcedParentRemoval)
		{
			ApplicationName = "ChildApp";
			RemoveName = "ParentApp";

			TCVector<TCVector<CStr>> AddCommands =
				{
					{"--application-add", "--from-file", State.m_TestAppArchive, "--name", RemoveName}
					, {"--application-add", "--from-file", State.m_TestAppArchive, "--name", ApplicationName, "--parent-application", RemoveName, "--update-tags", "TestTag"}
				}
			;
			for (auto &AddCommand : AddCommands)
			{
				auto AddResult = co_await AppManagerTestHelper.f_LaunchSimple(AppManagerInfo.m_RootDirectory / "AppManager", AddCommand, AppManagerInfo.m_RootDirectory)
					.f_Timeout(gs_Timeout, "Timed out adding an application")
				;
				if (AddResult.m_ExitCode)
					co_return DMibErrorInstance("Adding an application failed: {}"_f << AddResult.f_GetCombinedOut());
			}
		}

		CStr TestDirectory = AppManagerTestHelper.f_RootDirectory() / "HeldScript";
		CStr ScriptPath = TestDirectory / "UpdateScript.sh";
		CStr ScriptStartedPath = TestDirectory / "UpdateScript.Started";
		CStr CommandIDPath = TestDirectory / "UpdateScript.CommandID";

		TCSharedPointer<CTestStateChanges> pChanges = fg_Construct();
		co_await AppManagerTestHelper.f_SignalFileChanges(pChanges, "UpdateScript.Started");

		co_await
			(
				g_Dispatch / [TestDirectory, ScriptPath, ScriptStartedPath, CommandIDPath]() -> TCFuture<void>
				{
					co_await ECoroutineFlag_CaptureExceptions;

					CFile::fs_CreateDirectory(TestDirectory);

					CFile::fs_WriteStringToFile
						(
							ScriptPath
							, "#!/bin/bash\n"
							"sleep 600 &\n"
							"echo $! > '{}'\n"
							"touch '{}'\n"
							"wait\n"_f
							<< CommandIDPath
							<< ScriptStartedPath
							, false
						)
					;
					co_return {};
				}
			)
			.f_Timeout(gs_Timeout, "Timed out creating the script")
		;

		{
			CAppManagerInterface::CApplicationChangeSettings ChangeSettings;
			CAppManagerInterface::CApplicationSettings Settings;
			if (_bPostUpdate)
				Settings.m_UpdateScriptPostUpdate = ScriptPath;
			else
				Settings.m_UpdateScriptPreUpdate = ScriptPath;

			co_await AppManagerInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_ChangeSettings)
				(ApplicationName, ChangeSettings, Settings)
				.f_Timeout(gs_Timeout, "Timed out setting the update script")
			;
		}

		// Clean up a surviving child even if the test fails before shutdown. Its open output can keep the test running.
		auto KillCommand = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					CStr Path = CommandIDPath;
					co_await CAppManagerTestHelper::fs_KillCommandIfRunning(Path).f_Timeout(gs_Timeout, "Timed out killing the command of the script");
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
		auto HeldVersionID = PackageInfo.m_VersionID.m_VersionID;

		// The script writes the marker directly, so watch the file to wake the test when the script starts.
		NTime::CStopwatch Stopwatch(true);
		bool bScriptStarted = false;
		while (true)
		{
			umint Generation = pChanges->m_Generation;
			bScriptStarted = co_await
				(
					g_Dispatch / [ScriptStartedPath]()
					{
						return CFile::fs_FileExists(ScriptStartedPath);
					}
				)
			;
			if (bScriptStarted || !co_await pChanges->f_WaitForChange(Generation, gs_Timeout - Stopwatch.f_GetTime()))
				break;
		}
		DMibAssertTrue(bScriptStarted);

		auto fStopAppManager = [&]() -> TCUnsafeFuture<void>
			{
				co_await AppManagerInfo.m_Launch->f_Destroy().f_Timeout(gs_Timeout, "Timed out stopping the AppManager");
				AppManagerInfo.m_Launch.f_Clear();

				co_return {};
			}
		;

		Stopwatch.f_Start();
		if (_End != EEndUpdateScript::mc_Shutdown)
		{
			auto RemoveResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-remove", "--force", RemoveName}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(gs_Timeout, "Timed out removing the application")
			;
			DMibExpect(RemoveResult.m_ExitCode, ==, 0u);
		}
		else
			co_await fStopAppManager();
		DMibExpect(Stopwatch.f_GetTime(), <, 30.0);

		// A terminated child may still appear as a zombie until reaped.
		bool bCommandRunning = co_await CAppManagerTestHelper::fs_KillCommandIfRunning(CommandIDPath).f_Timeout(gs_Timeout, "Timed out checking the command of the script");
		DMibExpectFalse(bCommandRunning);

		if (_End != EEndUpdateScript::mc_Shutdown)
			co_await fStopAppManager();

		CStr StateFile = AppManagerInfo.m_RootDirectory / "AppManagerState.json";
		CEJsonSorted Application = co_await
			(
				g_Dispatch / [StateFile, ApplicationName]() -> TCFuture<CEJsonSorted>
				{
					co_await ECoroutineFlag_CaptureExceptions;

					CEJsonSorted StateJson = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile));
					co_return fg_Move(StateJson["Applications"][ApplicationName]);
				}
			)
			.f_Timeout(gs_Timeout, "Timed out reading state")
		;

		co_return fg_Tuple(HeldVersionID, fg_Move(Application));
	}
#endif
}

// Run the disconnected group change first because the remaining cases depend on the membership it records.
TCFuture<void> CAppManager_General_Tests::f_TestKnownHostsAfterReconnect(EKnownHostsAfterReconnectCases _Cases)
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

	CAppManagerTestHelper AppManagerTestHelper
		(
			_Cases == EKnownHostsAfterReconnectCases::mc_CoordinatedUpdate ? "AppManagerKnownHostsReconnectTests" : "AppManagerKnownHostsAgreementTests"
			, Options
			, gs_Timeout
		)
	;
	auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

	co_await AppManagerTestHelper.f_Setup(2);

	TCSharedPointer<CTestStateChanges> pChanges = fg_Construct();
	co_await AppManagerTestHelper.f_SignalFileChanges(pChanges, "AppManagerState.json");

	auto &State = *AppManagerTestHelper.m_pState;
	auto &MovingInfo = *State.m_AppManagerInfos.f_FindSmallest();
	auto &OtherInfo = *State.m_AppManagerInfos.f_FindLargest();
	CStr MovingHostID = MovingInfo.f_GetHostID();
	CStr OtherHostID = OtherInfo.f_GetHostID();

	auto fSetUpdateGroup = [&](CAppManagerTestHelper::CAppManagerInfo &_AppManager, CStr _Group) -> TCUnsafeFuture<void>
		{
			CAppManagerInterface::CApplicationChangeSettings ChangeSettings;
			CAppManagerInterface::CApplicationSettings Settings;
			Settings.m_UpdateGroup = _Group;

			co_await _AppManager.m_Interface.f_CallActor(&CAppManagerInterface::f_ChangeSettings)
				("TestApp", ChangeSettings, Settings)
				.f_Timeout(gs_Timeout, "Timed out changing update group")
			;

			co_return {};
		}
	;

	auto fSetConnected = [&](bool _bConnected) -> TCUnsafeFuture<void>
		{
			auto fChange = [&](CAppManagerTestHelper::CAppManagerInfo &_AppManager, CStr _OtherHostID)
				{
					auto NamespaceHosts = CAppManagerTestHelper::fs_NamespaceHosts("com.malterlib/Cloud/AppManagerCoordination", TCSet<CStr>{_OtherHostID});
					if (_bConnected)
						return _AppManager.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AllowHostsForNamespace)(fg_Move(NamespaceHosts));
					else
						return _AppManager.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_DisallowHostsForNamespace)(fg_Move(NamespaceHosts));
				}
			;

			co_await fChange(MovingInfo, OtherHostID).f_Timeout(gs_Timeout, "Timed out changing AppManager connection");
			co_await fChange(OtherInfo, MovingHostID).f_Timeout(gs_Timeout, "Timed out changing AppManager connection");

			co_return {};
		}
	;

	auto fHostKnown = [](CStr _RootDirectory, CStr _HostID) -> TCFuture<bool>
		{
			return g_Dispatch / [StateFile = _RootDirectory / "AppManagerState.json", _HostID]() -> TCFuture<bool>
				{
					co_await ECoroutineFlag_CaptureExceptions;

					CEJsonSorted State = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile));
					auto *pKnown = State.f_GetMember("KnownRemoteApplications", EJsonType_Object);
					auto *pGroup = pKnown ? pKnown->f_GetMember("TestGroupOther", EJsonType_Object) : nullptr;
					auto *pApplication = pGroup ? pGroup->f_GetMember("TestApp", EJsonType_Object) : nullptr;

					co_return pApplication && pApplication->f_GetMember(_HostID);
				}
			;
		}
	;

	auto fWaitForHostKnown = [&](CStr _Description, CStr _HostID, TCVector<CStr> _RootDirectories, bool _bKnown) -> TCUnsafeFuture<void>
		{
			CStr LastState = "No state read";
			NTime::CStopwatch Stopwatch(true);
			while (true)
			{
				umint Generation = pChanges->m_Generation;
				bool bAllExpected = true;
				for (auto &RootDirectory : _RootDirectories)
				{
					auto Result = co_await fHostKnown(RootDirectory, _HostID).f_Wrap();
					if (!Result)
						LastState = "Failed to read state of '{}': {}"_f << RootDirectory << Result.f_GetExceptionStr();
					else if (*Result != _bKnown)
						LastState = "'{}' {} '{}'"_f << RootDirectory << (*Result ? "knows" : "doesn't know") << _HostID;
					else
						continue;

					bAllExpected = false;
					break;
				}

				if (bAllExpected)
					co_return {};

				if (!co_await pChanges->f_WaitForChange(Generation, fp64(60.0 * NMib::NTest::gc_TimeoutMultiplier) - Stopwatch.f_GetTime()))
					break;
			}

			co_return DMibErrorInstance("Timed out waiting for {}. {}"_f << _Description << LastState);
		}
	;

	co_await fSetUpdateGroup(OtherInfo, "TestGroupOther");
	co_await fWaitForHostKnown("the AppManagers to know TestGroupOther/TestApp", OtherHostID, {MovingInfo.m_RootDirectory, OtherInfo.m_RootDirectory}, true);

	{
		DMibTestPath("Group change while disconnected");

		co_await fSetConnected(false);

		co_await fSetUpdateGroup(MovingInfo, "TestGroupOther");
		co_await fWaitForHostKnown("the moving AppManager to record its temporary group", MovingHostID, {MovingInfo.m_RootDirectory}, true);
		co_await fSetUpdateGroup(MovingInfo, "TestGroup");

		co_await fSetConnected(true);

		co_await fWaitForHostKnown("the other AppManager to learn the membership on reconnect", MovingHostID, {OtherInfo.m_RootDirectory}, true);
	}
	if (_Cases == EKnownHostsAfterReconnectCases::mc_CoordinatedUpdate)
	{
		DMibTestPath("Coordinated update after reconnect");

		TCSharedPointer<TCMap<CStr, TCVector<CAppManagerInterface::CUpdateNotification>>> pNotifications = fg_Construct();
		TCVector<TCActorSubscriptionWithID<>> NotificationSubscriptions;
		auto DestroySubscriptions = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto ToDestroy = fg_Move(NotificationSubscriptions);

					TCFutureVector<void> Destroys;
					for (auto &Subscription : ToDestroy)
						Subscription->f_Destroy() > Destroys;

					co_await fg_AllDone(Destroys);
					co_return {};
				}
			)
		;

		for (auto *pAppManager : TCVector<CAppManagerTestHelper::CAppManagerInfo *>{&MovingInfo, &OtherInfo})
		{
			NotificationSubscriptions.f_Insert
				(
					co_await pAppManager->m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
					(
						CAppManagerInterface::CSubscribeUpdateNotifications
						{
							.m_fOnNotification = g_ActorFunctor / [pNotifications, pChanges, HostID = pAppManager->f_GetHostID()]
							(CAppManagerInterface::CUpdateNotification _Notification) -> TCFuture<void>
							{
								(*pNotifications)[HostID].f_Insert(fg_Move(_Notification));
								pChanges->f_Changed();
								co_return {};
							}
						}
					)
					.f_Timeout(gs_Timeout, "Timed out subscribing to update notifications")
				)
			;
		}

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

		CStr FailedMessage;
		TCSet<CStr> FinishedHosts;
		TCSet<CStr> AllHosts = {MovingHostID, OtherHostID};
		NTime::CStopwatch Stopwatch(true);
		while (FinishedHosts != AllHosts && FailedMessage.f_IsEmpty())
		{
			umint Generation = pChanges->m_Generation;
			for (auto &Notifications : *pNotifications)
			{
				for (auto &Notification : Notifications)
				{
					if (Notification.m_Application != "TestApp" || Notification.m_VersionID.m_VersionID != PackageInfo.m_VersionID.m_VersionID)
						continue;
					if (Notification.m_Stage == CAppManagerInterface::EUpdateStage_Failed)
						FailedMessage = Notification.m_Message;
					else if (!Notification.m_bCoordinateWait && Notification.m_Stage == CAppManagerInterface::EUpdateStage_Finished)
						FinishedHosts[pNotifications->fs_GetKey(Notifications)];
				}
			}

			if (FinishedHosts == AllHosts || !FailedMessage.f_IsEmpty())
				break;

			if (!co_await pChanges->f_WaitForChange(Generation, fp64(60.0 * NMib::NTest::gc_TimeoutMultiplier) - Stopwatch.f_GetTime()))
				break;
		}

		DMibExpect(FailedMessage, ==, "");
		DMibExpect(FinishedHosts, ==, AllHosts);
	}
	if (_Cases == EKnownHostsAfterReconnectCases::mc_Agreement)
	{
		DMibTestPath("Removal while connected");

		auto Result = co_await AppManagerTestHelper.f_LaunchSimple
			(
				OtherInfo.m_RootDirectory / "AppManager"
				, {"--remove-known-host", "--group", "TestGroupOther", "--application", "TestApp", MovingHostID}
				, OtherInfo.m_RootDirectory
			)
			.f_Timeout(gs_Timeout, "Timed out removing known host")
		;
		DMibExpect(Result.m_ExitCode, !=, 0u);
		DMibExpectTrue(Result.f_GetCombinedOut().f_Find("is connected") >= 0);

		bool bKnown = co_await fHostKnown(OtherInfo.m_RootDirectory, MovingHostID);
		DMibExpectTrue(bKnown);
	}
	if (_Cases == EKnownHostsAfterReconnectCases::mc_Agreement)
	{
		DMibTestPath("Update waits for known hosts to agree after reconnect");

		co_await fSetConnected(false);

		auto RemoveResult = co_await AppManagerTestHelper.f_LaunchSimple
			(
				OtherInfo.m_RootDirectory / "AppManager"
				, {"--remove-known-host", "--group", "TestGroupOther", "--application", "TestApp", MovingHostID}
				, OtherInfo.m_RootDirectory
			)
			.f_Timeout(gs_Timeout, "Timed out removing known host")
		;
		DMibAssert(RemoveResult.m_ExitCode, ==, 0u);
		co_await fWaitForHostKnown("the other AppManager to drop the moving AppManager", MovingHostID, {OtherInfo.m_RootDirectory}, false);

		co_await fSetUpdateGroup(MovingInfo, "TestGroupOther");

		TCSharedPointer<TCVector<CAppManagerInterface::CUpdateNotification>> pNotifications = fg_Construct();
		TCActorSubscriptionWithID<> NotificationSubscription = co_await MovingInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
			(
				CAppManagerInterface::CSubscribeUpdateNotifications
				{
					.m_fOnNotification = g_ActorFunctor / [pNotifications, pChanges](CAppManagerInterface::CUpdateNotification _Notification) -> TCFuture<void>
					{
						pNotifications->f_Insert(fg_Move(_Notification));
						pChanges->f_Changed();
						co_return {};
					}
				}
			)
			.f_Timeout(gs_Timeout, "Timed out subscribing to update notifications")
		;
		auto DestroySubscription = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto ToDestroy = fg_Move(NotificationSubscription);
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

		auto fWaitForNotification = [&, VersionID = PackageInfo.m_VersionID.m_VersionID]
			(CStr _Description, TCFunction<bool (CAppManagerInterface::CUpdateNotification const &_Notification)> _fMatches) -> TCUnsafeFuture<void>
			{
				NTime::CStopwatch Stopwatch(true);
				while (true)
				{
					umint Generation = pChanges->m_Generation;
					for (auto &Notification : *pNotifications)
					{
						if (Notification.m_Application != "TestApp" || Notification.m_VersionID.m_VersionID != VersionID)
							continue;
						if (Notification.m_Stage == CAppManagerInterface::EUpdateStage_Failed)
							co_return DMibErrorInstance("Update failed: {}"_f << Notification.m_Message);
						if (_fMatches(Notification))
							co_return {};
					}

					if (!co_await pChanges->f_WaitForChange(Generation, fp64(60.0 * NMib::NTest::gc_TimeoutMultiplier) - Stopwatch.f_GetTime()))
						break;
				}

				co_return DMibErrorInstance("Timed out waiting for {}"_f << _Description);
			}
		;

		co_await fWaitForNotification
			(
				"the update to coordinate"
				, [&](CAppManagerInterface::CUpdateNotification const &_Notification)
				{
					return _Notification.m_bCoordinateWait;
				}
			)
		;

		// The two lists can differ immediately after reconnect. Wait for the membership exchange to converge before expecting coordinated
		// updates to finish.
		co_await fSetConnected(true);
		co_await fWaitForNotification
			(
				"the update to finish"
				, [](CAppManagerInterface::CUpdateNotification const &_Notification)
				{
					return !_Notification.m_bCoordinateWait && _Notification.m_Stage == CAppManagerInterface::EUpdateStage_Finished;
				}
			)
		;
	}

	co_return {};
}

void CAppManager_General_Tests::f_DoTests()
{
	DMibTestSuite("Remove Settings Of Older Versions")
	{
		// Stream the optional removal settings only when both sides support them because remote call parameters are consecutive on the
		// stream.
		auto fRoundTrip = [](uint32 _Version, uint64 &o_nBytes) -> bool
			{
				CAppManagerInterface::CApplicationRemove Remove;
				Remove.m_bDeleteApplicationData = true;

				NStream::TCBinaryStreamMemory<> Stream;
				DMibBinaryStreamVersion(Stream, _Version);
				Stream << Remove;
				o_nBytes = Stream.f_GetLength();

				Stream.f_SetPosition(0);
				CAppManagerInterface::CApplicationRemove Received;
				Stream >> Received;

				return Received.m_bDeleteApplicationData;
			}
		;

		uint64 nBytes = 0;
		DMibExpectFalse(fRoundTrip(CAppManagerInterface::EProtocolVersion_AddLaunchEnvironment - 1, nBytes));
		DMibExpect(nBytes, ==, 0);

		DMibExpectTrue(fRoundTrip(CAppManagerInterface::EProtocolVersion_Current, nBytes));
		DMibExpect(nBytes, >, 0);
	};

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

	DMibTestSuite("Remove Known Host") -> TCFuture<void>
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

		CAppManagerTestHelper AppManagerTestHelper("AppManagerRemoveKnownHostTests", Options, gs_Timeout);
		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(1);

		TCSharedPointer<CTestStateChanges> pStateChanges = fg_Construct();
		co_await AppManagerTestHelper.f_SignalFileChanges(pStateChanges, "AppManagerState.json");

		auto &AppManagerInfo = *AppManagerTestHelper.m_pState->m_AppManagerInfos.f_FindAny();
		auto fGetInstalled = [&]() -> TCUnsafeFuture<umint>
			{
				auto Installed = co_await AppManagerInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(gs_Timeout, "Timed out enumerating applications");
				co_return Installed.f_GetLen();
			}
		;

		co_await AppManagerTestHelper.f_InstallTestApp("TestApp2", "TestTag", "TestGroup2");
		co_await AppManagerTestHelper.f_InstallTestApp("TestApp3", "TestTag", "TestGroup3");

		umint nInstalled = co_await fGetInstalled();

		CStr StateFile = AppManagerInfo.m_RootDirectory / "AppManagerState.json";
		CStr HostID = AppManagerInfo.f_GetHostID();
		auto fGetKnownApplications = [StateFile, HostID]() -> TCFuture<TCSet<CStr>>
			{
				return g_Dispatch / [StateFile, HostID]() -> TCFuture<TCSet<CStr>>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						TCSet<CStr> KnownApplications;
						CEJsonSorted State = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile));
						if (auto *pKnown = State.f_GetMember("KnownRemoteApplications", EJsonType_Object))
						{
							for (auto &Group : pKnown->f_Object())
							{
								for (auto &Application : Group.f_Value().f_Object())
								{
									if (Group.f_Name().f_StartsWith("TestGroup") && Application.f_Value().f_GetMember(HostID))
										KnownApplications[fg_Format("{}/{}", Group.f_Name(), Application.f_Name())];
								}
							}
						}

						co_return fg_Move(KnownApplications);
					}
				;
			}
		;

		auto fWaitForKnownApplications = [&](TCSet<CStr> _Expected) -> TCUnsafeFuture<TCSet<CStr>>
			{
				CStr LastState = "No state read";
				NTime::CStopwatch Stopwatch(true);
				while (true)
				{
					umint Generation = pStateChanges->m_Generation;
					auto Result = co_await fGetKnownApplications().f_Wrap();
					if (Result)
					{
						if (*Result == _Expected)
							co_return fg_Move(*Result);

						LastState = "Known applications {vs}"_f << *Result;
					}
					else
						LastState = "Failed to read state: {}"_f << Result.f_GetExceptionStr();

					if (!co_await pStateChanges->f_WaitForChange(Generation, fp64(60.0 * NMib::NTest::gc_TimeoutMultiplier) - Stopwatch.f_GetTime()))
						break;
				}

				co_return DMibErrorInstance("Timed out waiting for known applications {vs}. {}"_f << _Expected << LastState);
			}
		;

		auto fRemoveKnownHost = [&](TCVector<CStr> _Filters) -> TCUnsafeFuture<uint32>
			{
				TCVector<CStr> Params = {"--remove-known-host"};
				Params.f_Insert(_Filters);
				Params.f_Insert(HostID);

				auto Result = co_await AppManagerTestHelper.f_LaunchSimple(AppManagerInfo.m_RootDirectory / "AppManager", Params, AppManagerInfo.m_RootDirectory)
					.f_Timeout(60.0 * NMib::NTest::gc_TimeoutMultiplier, "Timed out removing known host")
				;
				co_return Result.m_ExitCode;
			}
		;

		TCSet<CStr> AllKnown = {"TestGroup/TestApp", "TestGroup2/TestApp", "TestGroup3/TestApp"};

		TCActorSubscriptionWithID<> NonPeerSubscription;
		auto DestroyNonPeerSubscription = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto ToDestroy = fg_Move(NonPeerSubscription);
					if (ToDestroy)
						co_await ToDestroy->f_Destroy();
					co_return {};
				}
			)
		;
		{
			DMibTestPath("Installed");
			auto KnownApplications = co_await fWaitForKnownApplications(AllKnown);
			DMibExpect(KnownApplications, ==, AllKnown);
		}
		{
			DMibTestPath("Not a coordination peer");

			using CCoordinationInterface = NMib::NCloud::NAppManager::CAppManagerCoordinationInterface;

			// Give the test host access to the interface without making it a coordination peer.
			auto &State = *AppManagerTestHelper.m_pState;
			co_await State.m_TrustManager
				(
					&CDistributedActorTrustManager::f_AllowHostsForNamespace
					, CCoordinationInterface::mc_pDefaultNamespace
					, TCSet<CStr>{HostID}
					, CAppManagerTestHelper::mc_WaitForSubscriptions
				)
				.f_Timeout(gs_Timeout, "Timed out allowing the AppManager")
			;
			auto Coordination = co_await State.m_Subscriptions->f_SubscribeFromHostAsync<CCoordinationInterface>(HostID);

			auto Result = co_await Coordination.f_CallActor(&CCoordinationInterface::f_RemoveKnownHost)
				(CStr(), CStr(), HostID)
				.f_Timeout(gs_Timeout, "Timed out removing known host")
				.f_Wrap()
			;
			CStr Error = Result ? CStr() : Result.f_GetExceptionStr();
			DMibExpectTrue(Error.f_Find("coordinate updates with this one") >= 0);

			NonPeerSubscription = co_await Coordination.f_CallActor(&CCoordinationInterface::f_SubscribeToAppChanges)
				(
					g_ActorFunctor / [](TCVector<CCoordinationInterface::CAppChange> _Changes, bool _bInitial) -> TCFuture<void>
					{
						co_return {};
					}
				)
				.f_Timeout(gs_Timeout, "Timed out subscribing to app changes")
			;
		}
		{
			DMibTestPath("Permission");

			CStr AppManagerExecutable = AppManagerInfo.m_RootDirectory / "AppManager";
			CStr CommandLineHostID = co_await
				(
					g_Dispatch / [StateFile]() -> TCFuture<CStr>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						co_return CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile))["CommandLineHostID"].f_String();
					}
				)
			;

			auto fAddPermission = [&](CStr _Permission) -> TCUnsafeFuture<void>
				{
					co_await AppManagerInfo.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)
						(CAppManagerTestHelper::fs_Permissions(CommandLineHostID, TCMap<CStr, CPermissionRequirements>{{_Permission, {}}}))
						.f_Timeout(gs_Timeout, "Timed out adding permission")
					;

					co_return {};
				}
			;
			auto fRemovePermission = [&](CStr _Permission) -> TCUnsafeFuture<void>
				{
					co_await AppManagerInfo.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_RemovePermissions)
						(
							CDistributedActorTrustManagerInterface::CRemovePermissions
							{
								{CommandLineHostID, ""}
								, TCSet<CStr>{_Permission}
								, CAppManagerTestHelper::mc_WaitForSubscriptions
							}
						)
						.f_Timeout(gs_Timeout, "Timed out removing permission")
					;

					co_return {};
				}
			;

			auto fRemove = [&]() -> TCUnsafeFuture<CProcessLaunchActor::CSimpleLaunchResult>
				{
					co_return co_await AppManagerTestHelper.f_LaunchSimple
						(
							AppManagerExecutable
							, {"--remove-known-host", "--group", "TestGroup", "--application", "OtherApp", HostID}
							, AppManagerInfo.m_RootDirectory
						)
						.f_Timeout(gs_Timeout, "Timed out removing known host")
					;
				}
			;

			co_await fRemovePermission("AppManager/CommandAll");
			auto DeniedResult = co_await fRemove();
			DMibExpect(DeniedResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(DeniedResult.f_GetCombinedOut().f_Find("Access denied") >= 0);

			co_await fAddPermission("AppManager/Command/KnownHostRemove");
			auto AllowedResult = co_await fRemove();
			DMibExpect(AllowedResult.m_ExitCode, ==, 0u);

			co_await fAddPermission("AppManager/CommandAll");
			co_await fRemovePermission("AppManager/Command/KnownHostRemove");

			auto KnownApplications = co_await fGetKnownApplications();
			DMibExpect(KnownApplications, ==, AllKnown);
		}
		{
			DMibTestPath("No match");
			uint32 ExitCode = co_await fRemoveKnownHost({"--group", "TestGroup", "--application", "OtherApp"});
			DMibExpect(ExitCode, ==, 0u);
			auto KnownApplications = co_await fGetKnownApplications();
			DMibExpect(KnownApplications, ==, AllKnown);
		}
		{
			DMibTestPath("Running application");

			uint32 ExitCode = co_await fRemoveKnownHost({});
			DMibExpect(ExitCode, !=, 0u);
			auto KnownApplications = co_await fGetKnownApplications();
			DMibExpect(KnownApplications, ==, AllKnown);
		}

		for (auto &Name : TCVector<CStr>{"TestApp2", "TestApp3"})
		{
			co_await AppManagerInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_Remove)
				(Name, CAppManagerInterface::CApplicationRemove())
				.f_Timeout(gs_Timeout, "Timed out removing application")
			;
		}

		{
			DMibTestPath("Group and application");
			uint32 ExitCode = co_await fRemoveKnownHost({"--group", "TestGroup2", "--application", "TestApp"});
			DMibExpect(ExitCode, ==, 0u);
			auto KnownApplications = co_await fWaitForKnownApplications({"TestGroup/TestApp", "TestGroup3/TestApp"});
			DMibExpect(KnownApplications, ==, (TCSet<CStr>{"TestGroup/TestApp", "TestGroup3/TestApp"}));
		}
		{
			DMibTestPath("Group");
			uint32 ExitCode = co_await fRemoveKnownHost({"--group", "TestGroup3"});
			DMibExpect(ExitCode, ==, 0u);
			auto KnownApplications = co_await fWaitForKnownApplications({"TestGroup/TestApp"});
			DMibExpect(KnownApplications, ==, (TCSet<CStr>{"TestGroup/TestApp"}));
		}

		umint nInstalledAfterRemove = co_await fGetInstalled();
		DMibExpect(nInstalledAfterRemove, ==, nInstalled - 2);

		co_return {};
	};

	DMibTestSuite("Remove Known Host From Every AppManager") -> TCFuture<void>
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

		CAppManagerTestHelper AppManagerTestHelper("AppManagerRemoveKnownHostUpdateTests", Options, gs_Timeout);
		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(3);

		auto &State = *AppManagerTestHelper.m_pState;
		TCVector<CAppManagerTestHelper::CAppManagerInfo *> AppManagers;
		for (auto &Info : State.m_AppManagerInfos)
			AppManagers.f_Insert(&Info);
		DMibAssert(AppManagers.f_GetLen(), ==, 3);

		auto &CommandInfo = *AppManagers[0];
		auto &OtherInfo = *AppManagers[1];
		auto &RetiredInfo = *AppManagers[2];
		CStr RetiredHostID = RetiredInfo.f_GetHostID();
		TCVector<CAppManagerTestHelper::CAppManagerInfo *> RemainingAppManagers = {&CommandInfo, &OtherInfo};

		TCSharedPointer<CTestStateChanges> pChanges = fg_Construct();
		co_await AppManagerTestHelper.f_SignalFileChanges(pChanges, "AppManagerState.json");

		TCSharedPointer<TCMap<CStr, TCVector<CAppManagerInterface::CUpdateNotification>>> pNotifications = fg_Construct();
		TCVector<TCActorSubscriptionWithID<>> NotificationSubscriptions;
		auto DestroySubscriptions = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto ToDestroy = fg_Move(NotificationSubscriptions);

					TCFutureVector<void> Destroys;
					for (auto &Subscription : ToDestroy)
						Subscription->f_Destroy() > Destroys;

					co_await fg_AllDone(Destroys);
					co_return {};
				}
			)
		;

		for (auto *pAppManager : RemainingAppManagers)
		{
			NotificationSubscriptions.f_Insert
				(
					co_await pAppManager->m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
					(
						CAppManagerInterface::CSubscribeUpdateNotifications
						{
							.m_fOnNotification = g_ActorFunctor / [pNotifications, pChanges, HostID = pAppManager->f_GetHostID()]
							(CAppManagerInterface::CUpdateNotification _Notification) -> TCFuture<void>
							{
								(*pNotifications)[HostID].f_Insert(fg_Move(_Notification));
								pChanges->f_Changed();
								co_return {};
							}
						}
					)
					.f_Timeout(gs_Timeout, "Timed out subscribing to update notifications")
				)
			;
		}

		auto fWaitForNotifications = [&]
			(CStr _Description, CVersionManager::CVersionID _VersionID, TCFunction<bool (CAppManagerInterface::CUpdateNotification const &_Notification)> _fMatches) -> TCUnsafeFuture<void>
			{
				NTime::CStopwatch Stopwatch(true);
				while (true)
				{
					umint Generation = pChanges->m_Generation;
					bool bAllMatched = true;
					for (auto *pAppManager : RemainingAppManagers)
					{
						bool bMatched = false;
						for (auto &Notification : (*pNotifications)[pAppManager->f_GetHostID()])
						{
							if (Notification.m_Application != "TestApp" || Notification.m_VersionID.m_VersionID != _VersionID)
								continue;
							if (Notification.m_Stage == CAppManagerInterface::EUpdateStage_Failed)
								co_return DMibErrorInstance("Update failed: {}"_f << Notification.m_Message);
							if (_fMatches(Notification))
								bMatched = true;
						}

						if (!bMatched)
							bAllMatched = false;
					}

					if (bAllMatched)
						co_return {};

					if (!co_await pChanges->f_WaitForChange(Generation, fp64(60.0 * NMib::NTest::gc_TimeoutMultiplier) - Stopwatch.f_GetTime()))
						break;
				}

				co_return DMibErrorInstance("Timed out waiting for {}"_f << _Description);
			}
		;

		auto fRetiredHostKnownBy = [RetiredHostID](CStr _RootDirectory) -> TCFuture<bool>
			{
				return g_Dispatch / [StateFile = _RootDirectory / "AppManagerState.json", RetiredHostID]() -> TCFuture<bool>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted State = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile));
						auto *pKnown = State.f_GetMember("KnownRemoteApplications", EJsonType_Object);
						auto *pGroup = pKnown ? pKnown->f_GetMember("TestGroup", EJsonType_Object) : nullptr;
						auto *pApplication = pGroup ? pGroup->f_GetMember("TestApp", EJsonType_Object) : nullptr;

						co_return pApplication && pApplication->f_GetMember(RetiredHostID);
					}
				;
			}
		;

		// Wait for persisted membership because notification delivery and the state save are separate.
		auto fWaitForRetiredHostKnown = [&](CStr _Description) -> TCUnsafeFuture<void>
			{
				CStr LastState = "No state read";
				NTime::CStopwatch Stopwatch(true);
				while (true)
				{
					umint Generation = pChanges->m_Generation;
					bool bAllKnown = true;
					for (auto *pAppManager : RemainingAppManagers)
					{
						auto Result = co_await fRetiredHostKnownBy(pAppManager->m_RootDirectory).f_Wrap();
						if (Result && *Result)
							continue;

						LastState = Result ? CStr("'{}' doesn't list the host"_f << pAppManager->m_Name) : CStr("Failed to read state: {}"_f << Result.f_GetExceptionStr());
						bAllKnown = false;
						break;
					}

					if (bAllKnown)
						co_return {};

					if (!co_await pChanges->f_WaitForChange(Generation, fp64(60.0 * NMib::NTest::gc_TimeoutMultiplier) - Stopwatch.f_GetTime()))
						break;
				}

				co_return DMibErrorInstance("Timed out waiting for {}. {}"_f << _Description << LastState);
			}
		;

		auto fAppManagersListingRetiredHost = [&]() -> TCUnsafeFuture<TCSet<CStr>>
			{
				TCSet<CStr> Listing;
				for (auto *pAppManager : RemainingAppManagers)
				{
					if (co_await fRetiredHostKnownBy(pAppManager->m_RootDirectory))
						Listing[pAppManager->m_Name];
				}

				co_return fg_Move(Listing);
			}
		;

		auto fRemoveKnownHost = [&]() -> TCUnsafeFuture<CProcessLaunchActor::CSimpleLaunchResult>
			{
				co_return co_await AppManagerTestHelper.f_LaunchSimple(CommandInfo.m_RootDirectory / "AppManager", {"--remove-known-host", RetiredHostID}, CommandInfo.m_RootDirectory)
					.f_Timeout(gs_Timeout, "Timed out removing known host")
				;
			}
		;

		co_await fWaitForRetiredHostKnown("the AppManagers to learn the retired host");

		{
			DMibTestPath("Connected host");

			auto Result = co_await fRemoveKnownHost();
			DMibExpect(Result.m_ExitCode, !=, 0u);
			DMibExpectTrue(Result.f_GetCombinedOut().f_Find("is connected") >= 0);

			bool bKnown = co_await fRetiredHostKnownBy(CommandInfo.m_RootDirectory);
			DMibExpectTrue(bKnown);
		}

		CVersionManager::CVersionID WaitingVersionID;
		{
			DMibTestPath("Waiting");

			// Disconnect the retired host while keeping its membership so the fixture can exercise an update waiting for it.
			co_await RetiredInfo.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_DisallowHostsForNamespace)
				(CAppManagerTestHelper::fs_NamespaceHosts("com.malterlib/Cloud/AppManagerCoordination", TCSet<CStr>{CommandInfo.f_GetHostID(), OtherInfo.f_GetHostID()}))
				.f_Timeout(gs_Timeout, "Timed out disconnecting AppManagers")
			;
			for (auto *pAppManager : RemainingAppManagers)
			{
				co_await pAppManager->m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_DisallowHostsForNamespace)
					(CAppManagerTestHelper::fs_NamespaceHosts("com.malterlib/Cloud/AppManagerCoordination", TCSet<CStr>{RetiredHostID}))
					.f_Timeout(gs_Timeout, "Timed out disconnecting AppManagers")
				;
			}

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
			WaitingVersionID = PackageInfo.m_VersionID.m_VersionID;

			co_await fWaitForNotifications
				(
					"the updates to coordinate"
					, WaitingVersionID
					, [](CAppManagerInterface::CUpdateNotification const &_Notification)
					{
						return _Notification.m_bCoordinateWait;
					}
				)
			;
		}
		{
			DMibTestPath("Proceeds after removal");

			// Update notifications omit the host being waited for. Use the update stage to observe the blocked update.
			umint nFinishedBeforeRemoval = 0;
			for (auto *pAppManager : RemainingAppManagers)
			{
				for (auto &Notification : (*pNotifications)[pAppManager->f_GetHostID()])
				{
					if (Notification.m_VersionID.m_VersionID == WaitingVersionID && !Notification.m_bCoordinateWait && Notification.m_Stage == CAppManagerInterface::EUpdateStage_Finished)
						++nFinishedBeforeRemoval;
				}
			}
			DMibExpect(nFinishedBeforeRemoval, ==, 0u);

			auto Result = co_await fRemoveKnownHost();
			if (Result.m_ExitCode != 0)
				co_return DMibErrorInstance("Removing known host failed: {}"_f << Result.f_GetCombinedOut());

			auto Listing = co_await fAppManagersListingRetiredHost();
			DMibExpect(Listing, ==, TCSet<CStr>{});

			co_await fWaitForNotifications
				(
					"the updates to finish"
					, WaitingVersionID
					, [](CAppManagerInterface::CUpdateNotification const &_Notification)
					{
						return !_Notification.m_bCoordinateWait && _Notification.m_Stage == CAppManagerInterface::EUpdateStage_Finished;
					}
				)
			;
		}
		{
			DMibTestPath("Report");

			// Leave the retired host in the fake peer's list to simulate a peer that missed the removal.
			auto DistributionManager = co_await State.m_TrustManager(&CDistributedActorTrustManager::f_GetDistributionManager)
				.f_Timeout(gs_Timeout, "Timed out getting the distribution manager")
			;

			TCDistributedActor<CFakeCoordinationPeer> FakePeer = fg_ConstructDistributedActor<CFakeCoordinationPeer>(DistributionManager, "TestGroup", "TestApp", TCSet<CStr>{RetiredHostID});
			CDistributedActorPublication Publication;
			auto DestroyFakePeer = co_await fg_AsyncDestroy
				(
					[&]() -> TCFuture<void>
					{
						auto ToDestroyPublication = fg_Move(Publication);
						auto ToDestroy = fg_Move(FakePeer);

						if (ToDestroyPublication.f_IsValid())
							co_await ToDestroyPublication.f_Destroy();

						co_await fg_Move(ToDestroy).f_Destroy();
						co_return {};
					}
				)
			;

			co_await FakePeer(&CFakeCoordinationPeer::f_SetIgnoreRemovals, true).f_Timeout(gs_Timeout, "Timed out changing the fake AppManager");

			Publication = co_await FakePeer->f_Publish<CCoordinationInterface>(CCoordinationInterface::mc_pDefaultNamespace, 30.0).f_Timeout
				(
					gs_Timeout
					, "Timed out publishing the fake AppManager"
				)
			;

			co_await CommandInfo.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AllowHostsForNamespace)
				(CAppManagerTestHelper::fs_NamespaceHosts(CCoordinationInterface::mc_pDefaultNamespace, TCSet<CStr>{State.m_TestHostID}))
				.f_Timeout(gs_Timeout, "Timed out allowing the fake AppManager")
			;
			co_await FakePeer(&CFakeCoordinationPeer::f_WaitForSubscribed).f_Timeout(gs_Timeout, "Timed out waiting for the AppManager to subscribe to the fake AppManager");

			co_await fWaitForRetiredHostKnown("the AppManagers to learn the retired host from the fake AppManager");

			auto Result = co_await fRemoveKnownHost();
			DMibExpect(Result.m_ExitCode, !=, 0u);
			CStr Output = Result.f_GetCombinedOut();
			DMibExpectTrue(Output.f_Find(CStr("AppManager '{}' still lists host"_f << State.m_TestHostID)) >= 0);

			auto Listing = co_await fAppManagersListingRetiredHost();
			DMibExpect(Listing, ==, TCSet<CStr>{});

			co_await FakePeer(&CFakeCoordinationPeer::f_SetIgnoreRemovals, false).f_Timeout(gs_Timeout, "Timed out changing the fake AppManager");

			auto RetryResult = co_await fRemoveKnownHost();
			if (RetryResult.m_ExitCode != 0)
				co_return DMibErrorInstance("Removing known host again failed: {}"_f << RetryResult.f_GetCombinedOut());

			bool bFakeKnows = co_await FakePeer(&CFakeCoordinationPeer::f_HasKnownHost, CStr(), CStr(), RetiredHostID).f_Timeout(gs_Timeout, "Timed out checking the fake AppManager");
			DMibExpectFalse(bFakeKnows);
		}

		co_return {};
	};

	DMibTestSuite("Known Hosts After Reconnect") -> TCFuture<void>
	{
		co_await f_TestKnownHostsAfterReconnect(EKnownHostsAfterReconnectCases::mc_CoordinatedUpdate);
		co_return {};
	};

	DMibTestSuite("Known Hosts Agree After Reconnect") -> TCFuture<void>
	{
		co_await f_TestKnownHostsAfterReconnect(EKnownHostsAfterReconnectCases::mc_Agreement);
		co_return {};
	};

	DMibTestSuite("Own Host In Known Hosts") -> TCFuture<void>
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

		CAppManagerTestHelper AppManagerTestHelper("AppManagerKnownHostsStartupTests", Options, gs_Timeout);
		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(1);

		TCSharedPointer<CTestStateChanges> pStateChanges = fg_Construct();
		co_await AppManagerTestHelper.f_SignalFileChanges(pStateChanges, "AppManagerState.json");

		auto &AppManagerInfo = *AppManagerTestHelper.m_pState->m_AppManagerInfos.f_FindAny();
		CStr HostID = AppManagerInfo.f_GetHostID();
		CStr StateFile = AppManagerInfo.m_RootDirectory / "AppManagerState.json";

		auto fHostKnown = [StateFile, HostID](bool _bRemove) -> TCFuture<bool>
			{
				return g_Dispatch / [StateFile, HostID, _bRemove]() -> TCFuture<bool>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted State = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile));
						auto *pKnown = State.f_GetMember("KnownRemoteApplications", EJsonType_Object);
						auto *pGroup = pKnown ? pKnown->f_GetMember("TestGroup", EJsonType_Object) : nullptr;
						auto *pApplication = pGroup ? pGroup->f_GetMember("TestApp", EJsonType_Object) : nullptr;
						bool bKnown = pApplication && pApplication->f_GetMember(HostID);

						if (_bRemove && pKnown)
						{
							pKnown->f_RemoveMember("TestGroup");
							CFile::fs_WriteStringToFile(StateFile, State.f_ToString());
						}

						co_return bKnown;
					}
				;
			}
		;

		auto fWaitForHostKnown = [&](CStr _Description) -> TCUnsafeFuture<void>
			{
				CStr LastState = "No state read";
				NTime::CStopwatch Stopwatch(true);
				while (true)
				{
					umint Generation = pStateChanges->m_Generation;
					auto Result = co_await fHostKnown(false).f_Wrap();
					if (Result && *Result)
						co_return {};

					LastState = Result ? CStr("Host not known") : CStr("Failed to read state: {}"_f << Result.f_GetExceptionStr());
					if (!co_await pStateChanges->f_WaitForChange(Generation, fp64(60.0 * NMib::NTest::gc_TimeoutMultiplier) - Stopwatch.f_GetTime()))
						break;
				}

				co_return DMibErrorInstance("Timed out waiting for {}. {}"_f << _Description << LastState);
			}
		;

		{
			DMibTestPath("Restored At Startup");

			co_await fWaitForHostKnown("the AppManager to save its own host");

			co_await AppManagerTestHelper.f_StopAppManager(HostID);

			bool bKnownBeforeRemove = co_await fHostKnown(true);
			DMibExpectTrue(bKnownBeforeRemove);

			co_await AppManagerTestHelper.f_StartAppManager(HostID);

			co_await fWaitForHostKnown("the AppManager to save its own host restored at startup");
		}

		{
			DMibTestPath("After App Info Change");

			auto ChangeResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-change-settings", "--name", "TestApp", "--version-manager-application", "OtherApp", "--auto-update=false"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(gs_Timeout, "Timed out changing settings")
			;
			DMibAssert(ChangeResult.m_ExitCode, ==, 0u);

			auto fGetKnownApplications = [StateFile, HostID]() -> TCFuture<TCSet<CStr>>
				{
					return g_Dispatch / [StateFile, HostID]() -> TCFuture<TCSet<CStr>>
						{
							co_await ECoroutineFlag_CaptureExceptions;

							TCSet<CStr> KnownApplications;
							CEJsonSorted State = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile));
							if (auto *pKnown = State.f_GetMember("KnownRemoteApplications", EJsonType_Object))
							{
								for (auto &Group : pKnown->f_Object())
								{
									for (auto &Application : Group.f_Value().f_Object())
									{
										if (Application.f_Value().f_GetMember(HostID))
											KnownApplications[fg_Format("{}/{}", Group.f_Name(), Application.f_Name())];
									}
								}
							}

							co_return fg_Move(KnownApplications);
						}
					;
				}
			;

			TCSet<CStr> Expected = {"TestGroup/TestApp", "TestGroup/OtherApp"};
			TCSet<CStr> KnownApplications;
			NTime::CStopwatch Stopwatch(true);
			while (true)
			{
				umint Generation = pStateChanges->m_Generation;
				auto Result = co_await fGetKnownApplications().f_Wrap();
				if (Result)
				{
					KnownApplications = fg_Move(*Result);
					if (KnownApplications == Expected)
						break;
				}

				if (!co_await pStateChanges->f_WaitForChange(Generation, fp64(60.0 * NMib::NTest::gc_TimeoutMultiplier) - Stopwatch.f_GetTime()))
					break;
			}

			DMibExpect(KnownApplications, ==, Expected);
		}

		co_return {};
	};

	DMibTestSuite("Local Package Updates Without Known Hosts") -> TCFuture<void>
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

		CAppManagerTestHelper AppManagerTestHelper("AppManagerLocalPackageKnownHostsTests", Options, gs_Timeout);
		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(2);

		TCSharedPointer<CTestStateChanges> pStateChanges = fg_Construct();
		co_await AppManagerTestHelper.f_SignalFileChanges(pStateChanges, "AppManagerState.json");

		auto &State = *AppManagerTestHelper.m_pState;
		auto &LocalInfo = *State.m_AppManagerInfos.f_FindSmallest();
		auto &OtherInfo = *State.m_AppManagerInfos.f_FindLargest();
		CStr LocalHostID = LocalInfo.f_GetHostID();
		CStr OtherHostID = OtherInfo.f_GetHostID();
		CStr Platform = State.m_PackageInfo.m_VersionID.m_Platform;

		auto fCreatePackage = [&](CStr _Application, umint _Revision) -> TCUnsafeFuture<CStr>
			{
				CStr PackageDirectory = AppManagerTestHelper.f_RootDirectory() / ("{}Package{}"_f << _Application << _Revision);
				co_await
					(
						g_Dispatch / [PackageDirectory, Platform, _Application, _Revision]() -> TCFuture<void>
						{
							co_await ECoroutineFlag_CaptureExceptions;

							CEJsonSorted VersionInfo;
							VersionInfo["Application"] = _Application;
							VersionInfo["Version"] = "master/1.0.{}"_f << _Revision;
							VersionInfo["Platform"] = Platform;

							CFile::fs_CreateDirectory(PackageDirectory);
							CFile::fs_WriteStringToFile(PackageDirectory / (_Application + "VersionInfo.json"), VersionInfo.f_ToString());
							co_return {};
						}
					)
					.f_Timeout(gs_Timeout, "Timed out creating package")
				;

				co_return PackageDirectory;
			}
		;

		auto fRunCommand = [&](CAppManagerTestHelper::CAppManagerInfo &_AppManager, TCVector<CStr> _Params, CStr _Description) -> TCUnsafeFuture<void>
			{
				auto Result = co_await AppManagerTestHelper.f_LaunchSimple(_AppManager.m_RootDirectory / "AppManager", _Params, _AppManager.m_RootDirectory)
					.f_Timeout(60.0 * NMib::NTest::gc_TimeoutMultiplier, "Timed out {}"_f << _Description)
				;
				if (Result.m_ExitCode != 0)
					co_return DMibErrorInstance("Failed {}: {}"_f << _Description << Result.f_GetCombinedOut());

				co_return {};
			}
		;

		auto fGetKnownHosts = [](CStr _RootDirectory) -> TCFuture<TCMap<CStr, TCSet<CStr>>>
			{
				return g_Dispatch / [StateFile = _RootDirectory / "AppManagerState.json"]() -> TCFuture<TCMap<CStr, TCSet<CStr>>>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						TCMap<CStr, TCSet<CStr>> KnownHosts;
						CEJsonSorted State = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile));
						if (auto *pKnown = State.f_GetMember("KnownRemoteApplications", EJsonType_Object))
						{
							for (auto &Group : pKnown->f_Object())
							{
								for (auto &Application : Group.f_Value().f_Object())
								{
									auto &Hosts = KnownHosts[fg_Format("{}/{}", Group.f_Name(), Application.f_Name())];
									for (auto &Host : Application.f_Value().f_Object())
										Hosts[Host.f_Name()];
								}
							}
						}

						co_return fg_Move(KnownHosts);
					}
				;
			}
		;

		auto fWaitForKnownHosts = [&]
			(CStr _Description, CStr _RootDirectory, TCFunction<bool (TCMap<CStr, TCSet<CStr>> const &_KnownHosts)> _fExpected) -> TCUnsafeFuture<TCMap<CStr, TCSet<CStr>>>
			{
				CStr LastState = "No state read";
				NTime::CStopwatch Stopwatch(true);
				while (true)
				{
					umint Generation = pStateChanges->m_Generation;
					auto Result = co_await fGetKnownHosts(_RootDirectory).f_Wrap();
					if (Result)
					{
						if (_fExpected(*Result))
							co_return fg_Move(*Result);

						LastState = "Known hosts:";
						for (auto &Hosts : *Result)
							LastState += " {} {vs}"_f << Result->fs_GetKey(Hosts) << Hosts;
					}
					else
						LastState = "Failed to read state: {}"_f << Result.f_GetExceptionStr();

					if (!co_await pStateChanges->f_WaitForChange(Generation, fp64(60.0 * NMib::NTest::gc_TimeoutMultiplier) - Stopwatch.f_GetTime()))
						break;
				}

				co_return DMibErrorInstance("Timed out waiting for {}. {}"_f << _Description << LastState);
			}
		;

		CStr LocalPackage = co_await fCreatePackage("LocalOnly", 0);
		co_await fRunCommand
			(
				LocalInfo
				, {"--application-add", "--from-file", LocalPackage, "--name", "LocalOnly", "--settings-from-version-info=false", "--auto-update=false"}
				, "adding the local application"
			)
		;
		CStr OtherPackage = co_await fCreatePackage("OtherOnly", 0);
		co_await fRunCommand
			(
				OtherInfo
				, {"--application-add", "--from-file", OtherPackage, "--name", "OtherOnly", "--settings-from-version-info=false", "--auto-update=false"}
				, "adding the other application"
			)
		;

		{
			DMibTestPath("Connected");

			CAppManagerInterface::CApplicationChangeSettings ChangeSettings;
			CAppManagerInterface::CApplicationSettings Settings;
			Settings.m_UpdateGroup = "TestGroupSync";
			co_await OtherInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_ChangeSettings)("TestApp", ChangeSettings, Settings).f_Timeout(gs_Timeout, "Timed out changing update group");

			auto KnownHosts = co_await fWaitForKnownHosts
				(
					"the local AppManager to learn the other AppManager's group"
					, LocalInfo.m_RootDirectory
					, [&](TCMap<CStr, TCSet<CStr>> const &_KnownHosts)
					{
						auto *pHosts = _KnownHosts.f_FindEqual("TestGroupSync/TestApp");
						return pHosts && pHosts->f_FindEqual(OtherHostID);
					}
				)
			;

			DMibExpectTrue(KnownHosts.f_FindEqual("/") == nullptr);
		}
		{
			DMibTestPath("Disconnected");

			co_await LocalInfo.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_DisallowHostsForNamespace)
				(CAppManagerTestHelper::fs_NamespaceHosts("com.malterlib/Cloud/AppManagerCoordination", TCSet<CStr>{OtherHostID}))
				.f_Timeout(gs_Timeout, "Timed out disconnecting AppManagers")
			;
			co_await OtherInfo.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_DisallowHostsForNamespace)
				(CAppManagerTestHelper::fs_NamespaceHosts("com.malterlib/Cloud/AppManagerCoordination", TCSet<CStr>{LocalHostID}))
				.f_Timeout(gs_Timeout, "Timed out disconnecting AppManagers")
			;

			CStr UpdatePackage = co_await fCreatePackage("LocalOnly", 1);
			co_await fRunCommand
				(
					LocalInfo
					, {"--application-update-from-file", "--name", "LocalOnly", UpdatePackage}
					, "updating the local application while the other AppManager is disconnected"
				)
			;
		}
		{
			DMibTestPath("State saved by an earlier AppManager");

			co_await AppManagerTestHelper.f_StopAppManager(LocalHostID);

			co_await
				(
					g_Dispatch / [StateFile = LocalInfo.m_RootDirectory / "AppManagerState.json", LocalHostID, OtherHostID]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted State = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile));
						auto &EmptyKeyHosts = State["KnownRemoteApplications"][""][""];
						EmptyKeyHosts[LocalHostID] = true;
						EmptyKeyHosts[OtherHostID] = true;
						CFile::fs_WriteStringToFile(StateFile, State.f_ToString());

						co_return {};
					}
				)
				.f_Timeout(gs_Timeout, "Timed out changing state")
			;

			co_await AppManagerTestHelper.f_StartAppManager(LocalHostID);

			co_await fWaitForKnownHosts
				(
					"the AppManager to drop the hosts saved under an empty application"
					, LocalInfo.m_RootDirectory
					, [](TCMap<CStr, TCSet<CStr>> const &_KnownHosts)
					{
						return !_KnownHosts.f_FindEqual("/");
					}
				)
			;

			CStr UpdatePackage = co_await fCreatePackage("LocalOnly", 2);
			co_await fRunCommand
				(
					LocalInfo
					, {"--application-update-from-file", "--name", "LocalOnly", UpdatePackage}
					, "updating the local application with the state of an earlier AppManager"
				)
			;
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

		// Copying a package can give the installed files a later timestamp than a higher version already available from VersionManager.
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

		// Match the timestamp as well as the ID so an earlier build cannot satisfy the wait for a rebuild.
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

				// Capture the generation before awaiting fGetApplication so the next wait can detect a change that arrived during the fetch.
				NTime::CStopwatch Stopwatch{true};
				while (true)
				{
					umint Generation = pChanges->m_Generation;
					auto Application = co_await fGetApplication();
					if (Application.m_NewestUnconditionalVersion == _VersionID && Application.m_NewestUnconditionalVersionInfo.m_Time == _Time)
						co_return fg_Move(Application.m_WantVersion);

					if (!co_await pChanges->f_WaitForChange(Generation, gs_Timeout - Stopwatch.f_GetTime()))
						co_return DMibErrorInstance("Timed out waiting for AppManager to report version '{}'"_f << _VersionID);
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

			auto WantVersion = co_await fWantVersionAfterPublishingAt(fVersionID("master", 0, 8), fAfterInstalled(10.0), 0, CVersionManager::CStartUploadVersion::EFlag_None);
			DMibExpect(WantVersion, ==, Application.m_Version);
		}

		{
			DMibTestPath("Offered Version Without A Time");

			auto &State = *AppManagerTestHelper.m_pState;
			auto NoTimeVersionID = fVersionID("master", 9, 0);

			co_await
				(
					g_Dispatch / [VersionPath = State.m_VersionManagerDirectory / "Applications/CopiedTimes" / NoTimeVersionID.f_EncodeFileName()]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CFile::fs_CreateDirectory(VersionPath);
						CFile::fs_WriteStringToFile(VersionPath / "CopiedTimes", "Version without a time");

						CEJsonSorted VersionInfo = EJsonType_Object;
						VersionInfo["Configuration"] = "Release";
						CFile::fs_WriteStringToFile(VersionPath + ".json", VersionInfo.f_ToString(nullptr));
						co_return {};
					}
				)
				.f_Timeout(gs_Timeout, "Timed out writing version storage")
			;

			CStr RefreshOutput = co_await AppManagerTestHelper.f_LaunchTool(State.m_VersionManagerDirectory / "VersionManager", {"--refresh-versions"}, State.m_VersionManagerDirectory)
				.f_Timeout(gs_Timeout, "Timed out refreshing versions")
			;
			DMibExpectTrue(RefreshOutput.f_Find("1 added") >= 0);

			CVersionManager::CListVersions ListVersions;
			ListVersions.m_ForApplication = "CopiedTimes";
			auto Offered = co_await State.m_VersionManager.f_CallActor(&CVersionManager::f_ListVersions)(ListVersions).f_Timeout(gs_Timeout, "Timed out listing versions");
			auto *pOfferedVersions = Offered.m_Versions.f_FindEqual("CopiedTimes");
			DMibAssertTrue(pOfferedVersions != nullptr);
			auto *pNoTimeVersion = pOfferedVersions->f_FindEqual(NoTimeVersionID);
			DMibAssertTrue(pNoTimeVersion != nullptr);
			DMibExpectFalse(pNoTimeVersion->m_Time.f_IsValid());

			auto Available = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetAvailableVersions)("CopiedTimes").f_Timeout(gs_Timeout, "Timed out listing versions");
			auto *pAvailableVersions = Available.f_FindEqual("CopiedTimes");
			DMibAssertTrue(pAvailableVersions != nullptr);
			DMibExpectFalse(pAvailableVersions->f_IsEmpty());

			bool bOffersVersionWithoutTime = false;
			for (auto &Version : *pAvailableVersions)
			{
				if (Version.m_VersionID == NoTimeVersionID || !Version.m_VersionInfo.m_Time.f_IsValid())
					bOffersVersionWithoutTime = true;
			}
			DMibExpectFalse(bOffersVersionWithoutTime);

			DMibExpect((co_await fGetApplication()).m_WantVersion, !=, NoTimeVersionID);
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

		{
			DMibTestPath("Reinstall Of A Version Installed Without A Time");

			auto Before = co_await fGetApplication();
			DMibAssert(Before.m_Version, ==, fVersionID("master", 1, 2));

			co_await AppManagerTestHelper.f_StopAppManager(AppManagerInfo.f_GetHostID());

			co_await
				(
					g_Dispatch / [StateFile = AppManagerInfo.m_RootDirectory / "AppManagerState.json"]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted State = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile));
						State["Applications"]["CopiedTimes"]["LastInstalledVersionInfo"]["Time"] = NTime::CTime();
						CFile::fs_WriteStringToFile(StateFile, State.f_ToString());
						co_return {};
					}
				)
				.f_Timeout(gs_Timeout, "Timed out changing state")
			;

			co_await AppManagerTestHelper.f_StartAppManager(AppManagerInfo.f_GetHostID());

			auto UpdateResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-update-from-file", "--name", "CopiedTimes", AppManagerTestHelper.f_RootDirectory() / "CopiedTimesRetriedPackage"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(gs_Timeout, "Timed out updating application")
			;
			DMibAssert(UpdateResult.m_ExitCode, ==, 0u);

			auto After = co_await fGetApplication();
			DMibExpect(After.m_Version, ==, Before.m_Version);
			DMibExpectTrue(After.m_VersionInfo.m_Time.f_IsValid());
			DMibExpect(After.m_VersionInfo.m_Time, !=, NTime::CTimeConvert::fs_FromUnixMilliseconds(0));
		}

		{
			DMibTestPath("Downgrade To An Explicit Version");

			auto OlderVersionID = fVersionID("master", 0, 9);
			auto Before = co_await fGetApplication();
			DMibAssert(Before.m_Version, !=, OlderVersionID);

			CAppManagerInterface::CApplicationUpdate Update;
			Update.m_Version = OlderVersionID.m_VersionID;
			Update.m_Platform = OlderVersionID.m_Platform;
			Update.m_bUpdateSettings = false;
			co_await Interface.f_CallActor(&CAppManagerInterface::f_Update)("CopiedTimes", Update).f_Timeout(gs_Timeout, "Timed out updating application");

			auto After = co_await fGetApplication();
			DMibExpect(After.m_Version, ==, OlderVersionID);
			DMibExpect(After.m_VersionInfo.m_Time, ==, InstalledTime - NTime::CTimeSpanConvert::fs_CreateSpanFromSeconds(10.0));
		}

		{
			DMibTestPath("Add Removes Downloads Of Interrupted Adds");

			CStr DownloadRoot = AppManagerInfo.m_RootDirectory / "App/InterruptedDownload/TempVersionDownload";
			co_await
				(
					g_Dispatch / [DownloadRoot]
					{
						CFile::fs_CreateDirectory(DownloadRoot / "Interrupted");
						CFile::fs_WriteStringToFile(DownloadRoot / "Interrupted/Package.tar", "Partial package");
					}
				)
				.f_Timeout(gs_Timeout, "Timed out creating download")
			;

			CAppManagerInterface::CApplicationAdd Add;
			Add.m_Version = fVersionID("master", 0, 9);
			CAppManagerInterface::CApplicationSettings Settings;
			Settings.m_VersionManagerApplication = "CopiedTimes";
			Settings.m_AutoUpdate = false;
			co_await Interface.f_CallActor(&CAppManagerInterface::f_Add)("InterruptedDownload", Add, Settings).f_Timeout(gs_Timeout, "Timed out adding application");

			bool bDownloadRootExists = co_await
				(
					g_Dispatch / [DownloadRoot]
					{
						return CFile::fs_FileExists(DownloadRoot);
					}
				)
				.f_Timeout(gs_Timeout, "Timed out checking download")
			;
			DMibExpectFalse(bDownloadRootExists);

			co_await Interface.f_CallActor(&CAppManagerInterface::f_Remove)
				("InterruptedDownload", CAppManagerInterface::CApplicationRemove())
				.f_Timeout(gs_Timeout, "Timed out removing application")
			;
		}

		{
			DMibTestPath("Pending Self-Update Of An Earlier AppManager");

			CStr StateFile = AppManagerInfo.m_RootDirectory / "AppManagerState.json";
			TCSharedPointer<CTestStateChanges> pStateChanges = fg_Construct();
			co_await AppManagerTestHelper.f_SignalFileChanges(pStateChanges, "AppManagerState.json");

			co_await AppManagerTestHelper.f_StopAppManager(AppManagerInfo.f_GetHostID());

			CEJsonSorted Installed = co_await
				(
					g_Dispatch / [StateFile]() -> TCFuture<CEJsonSorted>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted State = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile));
						auto &Application = State["Applications"]["CopiedTimes"];
						CEJsonSorted InstalledBefore =
							{
								"Version"_= Application["LastInstalledVersion"]
								, "Time"_= Application["LastInstalledVersionInfo"]["Time"].f_Date()
							}
						;

						Application["LastInstalledVersionFinished"] = fg_TempCopy(Application["LastInstalledVersion"]);
						Application["LastInstalledVersionFinished"]["Platform"] = "EarlierPlatform";
						Application["LastInstalledVersionInfoFinished"]["Time"]
							= Application["LastInstalledVersionInfo"]["Time"].f_Date() - NTime::CTimeSpanConvert::fs_CreateSpanFromSeconds(3600.0)
						;

						CEJsonSorted PendingSelfUpdate =
							{
								"Name"_= "CopiedTimes"
								, "VersionID"_= Application["LastInstalledVersion"]
								, "VersionTime"_= NTime::CTime()
								, "VersionRetrySequence"_= 0
								, "StartUpdateTime"_= NTime::CTime::fs_NowUTC()
								, "UniqueUpdateID"_= "EarlierAppManager"
							}
						;
						State["PendingSelfUpdateProcess"] = fg_Move(PendingSelfUpdate);

						CFile::fs_WriteStringToFile(StateFile, State.f_ToString());
						co_return fg_Move(InstalledBefore);
					}
				)
				.f_Timeout(gs_Timeout, "Timed out changing state")
			;
			CEJsonSorted InstalledVersion = Installed["Version"];
			CEJsonSorted InstalledTime = Installed["Time"];
			DMibAssertTrue(InstalledVersion.f_IsObject());

			co_await AppManagerTestHelper.f_StartAppManager(AppManagerInfo.f_GetHostID());

			NTime::CStopwatch Stopwatch(true);
			bool bFinished = false;
			while (!bFinished)
			{
				umint Generation = pStateChanges->m_Generation;
				bFinished = co_await
					(
						g_Dispatch / [StateFile, InstalledVersion, InstalledTime]() -> TCFuture<bool>
						{
							co_await ECoroutineFlag_CaptureExceptions;

							CEJsonSorted State = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile));
							auto *pApplications = State.f_GetMember("Applications", EJsonType_Object);
							auto *pApplication = pApplications ? pApplications->f_GetMember("CopiedTimes", EJsonType_Object) : nullptr;
							if (!pApplication || State.f_GetMember("PendingSelfUpdateProcess"))
								co_return false;

							auto fIsInstalled = [&](CStr const &_Version, CStr const &_VersionInfo)
								{
									auto *pVersion = pApplication->f_GetMember(_Version);
									auto *pVersionInfo = pApplication->f_GetMember(_VersionInfo, EJsonType_Object);
									auto *pTime = pVersionInfo ? pVersionInfo->f_GetMember("Time") : nullptr;
									return pVersion && *pVersion == InstalledVersion && pTime && *pTime == InstalledTime;
								}
							;

							co_return fIsInstalled("LastInstalledVersion", "LastInstalledVersionInfo") && fIsInstalled("LastInstalledVersionFinished", "LastInstalledVersionInfoFinished");
						}
					)
					.f_Timeout(gs_Timeout, "Timed out reading state")
				;

				if (!bFinished && !co_await pStateChanges->f_WaitForChange(Generation, gs_Timeout - Stopwatch.f_GetTime()))
					break;
			}
			DMibExpectTrue(bFinished);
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

		fp64 UpdateNotificationTimeout = 0.25;
		AppManagerTestHelper.m_pState->m_ExtraAppManagerParams.f_Insert("--update-notification-timeout={}"_f << UpdateNotificationTimeout);

		co_await AppManagerTestHelper.f_Setup(1);

		auto &State = *AppManagerTestHelper.m_pState;
		auto &AppManagerInfo = *State.m_AppManagerInfos.f_FindAny();

		TCSharedPointer<CTestStateChanges> pChanges = fg_Construct();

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

		// Use the callback that returns promptly to observe stage changes independently of the held callbacks.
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
						// Copy the callback state before suspension because unsubscription destroys the functor.
						auto pState = pSelfUnsubscribing;
						auto pStateChanges = pChanges;
						if (pState->m_bUnsubscribing || _Notification.m_Application != "TestApp")
							co_return {};

						pState->m_bUnsubscribing = true;
						auto ToDestroy = fg_Move(pState->m_Subscription);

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

		CAppManagerTestHelper AppManagerTestHelper("AppManagerHeldNotificationTests", Options, gs_Timeout);
		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(1);

		auto &State = *AppManagerTestHelper.m_pState;
		auto &AppManagerInfo = *State.m_AppManagerInfos.f_FindAny();

		TCSharedPointer<CTestStateChanges> pChanges = fg_Construct();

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

			HeldSubscription.f_Clear();
			ObserverSubscription.f_Clear();
		}

		co_return {};
	};

	DMibTestSuite("Refused Commands") -> TCFuture<void>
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

		CAppManagerTestHelper AppManagerTestHelper("AppManagerRefusedCommandTests", Options, gs_Timeout);
		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(1);

		auto &AppManagerInfo = *AppManagerTestHelper.m_pState->m_AppManagerInfos.f_FindAny();
		CStr StateFile = AppManagerInfo.m_RootDirectory / "AppManagerState.json";

		auto fRun = [&](TCVector<CStr> _Params) -> TCUnsafeFuture<CProcessLaunchActor::CSimpleLaunchResult>
			{
				co_return co_await AppManagerTestHelper.f_LaunchSimple(AppManagerInfo.m_RootDirectory / "AppManager", _Params, AppManagerInfo.m_RootDirectory)
					.f_Timeout(gs_Timeout, "Timed out running a command")
				;
			}
		;

		{
			DMibTestPath("Commands Without Permission");

			auto AllowedResult = co_await fRun({"--cancel-all-updates"});
			DMibExpect(AllowedResult.m_ExitCode, ==, 0u);

			CStr CommandLineHostID = co_await
				(
					g_Dispatch / [StateFile]() -> TCFuture<CStr>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						co_return CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile))["CommandLineHostID"].f_String();
					}
				)
				.f_Timeout(gs_Timeout, "Timed out reading state")
			;

			auto RemoveResult = co_await fRun({"--trust-permission-remove", "--host", CommandLineHostID, "AppManager/AppAll"});
			DMibAssert(RemoveResult.m_ExitCode, ==, 0u);

			auto DeniedResult = co_await fRun({"--cancel-all-updates"});
			DMibExpect(DeniedResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(DeniedResult.f_GetCombinedOut().f_Find("Access denied") >= 0);

			auto RemoveEnvironmentsResult = co_await fRun({"--trust-permission-remove", "--host", CommandLineHostID, "AppManager/EnvironmentAll"});
			DMibAssert(RemoveEnvironmentsResult.m_ExitCode, ==, 0u);

			auto DeniedShellResult = co_await fRun({"--environment-bash", "--name", "MountEnv"});
			DMibExpect(DeniedShellResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(DeniedShellResult.f_GetCombinedOut().f_Find("Access denied") >= 0);
		}

		{
			DMibTestPath("Remove Encrypted Storage That A Container Mounts");

			co_await AppManagerTestHelper.f_StopAppManager(AppManagerInfo.f_GetHostID());

			// Neither encryption nor a container runtime is available everywhere, and the refusal needs only the settings
			co_await
				(
					g_Dispatch / [StateFile, MountPath = AppManagerInfo.m_RootDirectory + "/./App/"]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted State = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(StateFile));
						State["Applications"]["TestApp"]["EncryptionStorage"] = "/dev/null";

						auto &Environment = State["Environments"]["MountEnv"];
						Environment["Type"] = "Container";
						Environment["ContainerImage"] = "ubuntu:24.04";
						Environment["AutoStart"] = false;
						Environment["ContainerExtraMounts"][MountPath] = "/Data";

						CFile::fs_WriteStringToFile(StateFile, State.f_ToString());
						co_return {};
					}
				)
				.f_Timeout(gs_Timeout, "Timed out changing state")
			;

			co_await AppManagerTestHelper.f_StartAppManager(AppManagerInfo.f_GetHostID());

			auto RemoveResult = co_await fRun({"--application-remove", "TestApp"});
			DMibExpect(RemoveResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(RemoveResult.f_GetCombinedOut().f_Find("because environment 'MountEnv' mounts its encrypted storage") >= 0);

			auto ForcedResult = co_await fRun({"--application-remove", "--force", "TestApp"});
			DMibExpect(ForcedResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(ForcedResult.f_GetCombinedOut().f_Find("because environment 'MountEnv' mounts its encrypted storage") >= 0);
		}

		co_return {};
	};

	DMibTestSuite("Child Update Waits For Its Parent") -> TCFuture<void>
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

		CAppManagerTestHelper AppManagerTestHelper("AppManagerChildUpdateTests", Options, gs_Timeout);
		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(1);

		auto &State = *AppManagerTestHelper.m_pState;
		auto &AppManagerInfo = *State.m_AppManagerInfos.f_FindAny();

		CStr ParentPackage = AppManagerTestHelper.f_RootDirectory() / "ParentPackage";
		co_await
			(
				g_Dispatch / [ParentPackage, Platform = State.m_PackageInfo.m_VersionID.m_Platform]() -> TCFuture<void>
				{
					co_await ECoroutineFlag_CaptureExceptions;

					CFile::fs_CreateDirectory(ParentPackage);
					CFile::fs_WriteStringToFile(ParentPackage / "Parent.txt", "Parent");

					CEJsonSorted VersionInfo;
					VersionInfo["Application"] = "ParentApp";
					VersionInfo["Version"] = "master/1.0.0";
					VersionInfo["Platform"] = Platform;

					CFile::fs_WriteStringToFile(ParentPackage / "ParentAppVersionInfo.json", VersionInfo.f_ToString());

					co_return {};
				}
			)
			.f_Timeout(gs_Timeout, "Timed out creating the package of the parent")
		;

		auto fLaunch = [&](TCVector<CStr> _Params) -> TCUnsafeFuture<void>
			{
				auto Result = co_await AppManagerTestHelper.f_LaunchSimple(AppManagerInfo.m_RootDirectory / "AppManager", _Params, AppManagerInfo.m_RootDirectory)
					.f_Timeout(gs_Timeout, "Timed out running a command")
				;
				if (Result.m_ExitCode)
					co_return DMibErrorInstance("'{}' failed: {}"_f << _Params[0] << Result.f_GetCombinedOut());

				co_return {};
			}
		;
		TCVector<CStr> AddParent = {"--application-add", "--force-install", "--from-file", ParentPackage, "--name", "ParentApp"};

		co_await fLaunch(AddParent);
		co_await fLaunch
			(
				{
					"--application-add"
					, "--from-file"
					, State.m_TestAppArchive
					, "--name"
					, "ChildApp"
					, "--parent-application"
					, "ParentApp"
					, "--update-tags"
					, "TestTag"
				}
			)
		;

		TCSharedPointer<CTestStateChanges> pChanges = fg_Construct();
		TCSharedPointer<TCVector<CAppManagerInterface::CUpdateNotification>> pNotifications = fg_Construct();
		TCActorSubscriptionWithID<> Subscription = co_await AppManagerInfo.m_Interface.f_CallActor(&CAppManagerInterface::f_SubscribeUpdateNotifications)
			(
				CAppManagerInterface::CSubscribeUpdateNotifications
				{
					.m_fOnNotification = g_ActorFunctor / [pNotifications, pChanges](CAppManagerInterface::CUpdateNotification _Notification) -> TCFuture<void>
					{
						pNotifications->f_Insert(fg_Move(_Notification));
						pChanges->f_Changed();
						co_return {};
					}
				}
			)
			.f_Timeout(gs_Timeout, "Timed out subscribing to update notifications")
		;
		auto DestroySubscription = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto ToDestroy = fg_Move(Subscription);
					if (ToDestroy)
						co_await ToDestroy->f_Destroy();
					co_return {};
				}
			)
		;

		co_await fLaunch({"--application-remove", "ParentApp"});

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

		auto fFinished = [&](CStr const &_Application) -> bool
			{
				for (auto &Notification : *pNotifications)
				{
					if (Notification.m_Application == _Application && Notification.m_Stage == CAppManagerInterface::EUpdateStage_Finished)
						return true;
				}

				return false;
			}
		;

		// The update of the other application shows that AppManager has handled the new version
		co_await pChanges->f_WaitFor
			(
				"the update of the application without a parent"
				, gs_Timeout
				, [&]
				{
					return fFinished("TestApp");
				}
			)
		;
		DMibExpectFalse(fFinished("ChildApp"));

		co_await fLaunch(AddParent);
		co_await pChanges->f_WaitFor
			(
				"the update of the child"
				, gs_Timeout
				, [&]
				{
					return fFinished("ChildApp");
				}
			)
		;
		DMibExpectTrue(fFinished("ChildApp"));

		TCSet<CStr> ChildUpdates;
		for (auto &Notification : *pNotifications)
		{
			if (Notification.m_Application == "ChildApp")
				ChildUpdates[Notification.m_UpdateID];
		}
		DMibExpect(ChildUpdates.f_GetLen(), ==, 1);

		co_return {};
	};

	DMibTestSuite("Shutdown During Post-Launch Notification") -> TCFuture<void>
	{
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
		// Hold the notification after replacement to check that saving application state does not depend on the subscriber.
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

#ifndef DPlatformFamily_Windows
	DMibTestSuite("Shutdown During Pre-Update Script") -> TCFuture<void>
	{
		auto [HeldVersionID, Application] = co_await fg_EndDuringUpdateScript("AppManagerPreUpdateScriptShutdownTests", false);

		auto *pInstalled = Application.f_GetMember("LastInstalledVersion", EJsonType_Object);
		DMibAssertTrue(pInstalled != nullptr);
		DMibExpect(CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pInstalled).m_VersionID, !=, HeldVersionID);

		auto *pPreventLaunch = Application.f_GetMember("PreventLaunchUpdate", EJsonType_Boolean);
		DMibAssertTrue(pPreventLaunch != nullptr);
		DMibExpectTrue(pPreventLaunch->f_Boolean());

		co_return {};
	};

	DMibTestSuite("Shutdown During Post-Update Script") -> TCFuture<void>
	{
		auto [HeldVersionID, Application] = co_await fg_EndDuringUpdateScript("AppManagerPostUpdateScriptShutdownTests", true);

		auto *pInstalled = Application.f_GetMember("LastInstalledVersion", EJsonType_Object);
		DMibAssertTrue(pInstalled != nullptr);
		DMibExpect(CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pInstalled).m_VersionID, ==, HeldVersionID);

		auto *pMigrated = Application.f_GetMember("LastMigratedVersion", EJsonType_Object);
		DMibAssertTrue(pMigrated != nullptr);
		DMibExpect(CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pMigrated).m_VersionID, !=, HeldVersionID);

		auto *pPreventLaunch = Application.f_GetMember("PreventLaunchUpdate", EJsonType_Boolean);
		DMibAssertTrue(pPreventLaunch != nullptr);
		DMibExpectFalse(pPreventLaunch->f_Boolean());

		co_return {};
	};

	DMibTestSuite("Forced Removal During Pre-Update Script") -> TCFuture<void>
	{
		auto [HeldVersionID, Application] = co_await fg_EndDuringUpdateScript("AppManagerForcedRemovalScriptTests", false, EEndUpdateScript::mc_ForcedRemoval);

		// The update that the script belonged to must not save the application again
		DMibExpectFalse(Application.f_IsValid());

		co_return {};
	};

	DMibTestSuite("Forced Parent Removal During Post-Update Script") -> TCFuture<void>
	{
		auto [HeldVersionID, Application] = co_await fg_EndDuringUpdateScript("AppManagerForcedParentRemovalScriptTests", true, EEndUpdateScript::mc_ForcedParentRemoval);

		auto *pInstalled = Application.f_GetMember("LastInstalledVersion");
		DMibAssertTrue(pInstalled != nullptr);
		DMibExpect(CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pInstalled).m_VersionID, ==, HeldVersionID);

		auto *pMigrated = Application.f_GetMember("LastMigratedVersion");
		DMibAssertTrue(pMigrated != nullptr);
		DMibExpect(CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pMigrated).m_VersionID, !=, HeldVersionID);

		// The new version must not start on data that is not migrated when the parent is added again
		auto *pPreventLaunch = Application.f_GetMember("PreventLaunchUpdate", EJsonType_Boolean);
		DMibAssertTrue(pPreventLaunch != nullptr);
		DMibExpectTrue(pPreventLaunch->f_Boolean());

		co_return {};
	};
#endif
}

DMibTestRegister(CAppManager_General_Tests, Malterlib::Cloud);
