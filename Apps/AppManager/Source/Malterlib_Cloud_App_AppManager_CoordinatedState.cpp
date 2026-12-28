// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	namespace
	{
		void fg_RemoveStateHost(CEJsonSortedYaml &o_Groups, CStr const &_Group, CStr const &_Application, CStr const &_HostID)
		{
			auto *pGroup = o_Groups.f_GetMember(_Group, EJsonType_Object);
			if (!pGroup)
				return;

			auto *pApplication = pGroup->f_GetMember(_Application, EJsonType_Object);
			if (!pApplication || !pApplication->f_RemoveMember(_HostID) || !pApplication->f_Object().f_IsEmpty())
				return;

			pGroup->f_RemoveMember(_Application);
			if (pGroup->f_Object().f_IsEmpty())
				o_Groups.f_RemoveMember(_Group);
		}
	}

	TCFuture<void> CAppManagerActor::fp_SubscribeCoordinationInterface()
	{
		mp_RemoteAppManagers = co_await mp_State.m_TrustManager->f_SubscribeTrustedActors<CAppManagerCoordinationInterface>();

		co_await mp_RemoteAppManagers.f_OnActor
			(
				g_ActorFunctor / [this](TCDistributedActor<CAppManagerCoordinationInterface> _NewActor, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					auto &RemoteActor = mp_RemoteAppManagerState[_ActorInfo.m_HostInfo.m_HostID];
					if (RemoteActor.m_ByActorLink.f_IsInTree())
						mp_RemoteAppManagerStateByActor.f_Remove(RemoteActor);
					RemoteActor.m_Actor = _NewActor;
					RemoteActor.m_HostInfo = _ActorInfo;
					mp_RemoteAppManagerStateByActor.f_Insert(RemoteActor);
					RemoteActor.m_bInitialStateReceived = false;

					// It can have subscribed before it was trusted
					if (RemoteActor.m_fOnChange && fp_IsCoordinatingAppManager(RemoteActor))
						fp_SendInitialInfoToRemoteAppManager(RemoteActor);

					co_await fp_NewRemoteAppManager(RemoteActor.f_GetHostID(), RemoteActor.m_Actor);

					co_return {};
				}
				, g_ActorFunctor / [this](TCWeakDistributedActor<CActor> _RemovedActor, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					auto pActor = mp_RemoteAppManagerStateByActor.f_FindEqual(_RemovedActor);
					if (!pActor)
						co_return {};
					mp_RemoteAppManagerStateByActor.f_Remove(pActor);

					if (!pActor->m_fOnChange)
					{
						mp_RemoteAppManagerState.f_Remove(pActor);
						co_return {};
					}

					// After a reconnect, the subscription can already belong to the actor that replaces this one
					pActor->f_Clear();
					pActor->m_bInitialStateReceived = false;
					pActor->m_OnChangeSubscription.f_Clear();
					pActor->m_Actor.f_Clear();

					co_return {};
				}
				, "Malterlib/Cloud/AppManager"
				, "Failed to handle '{}' for remote app manager"
			)
		;

		co_return {};
	}

	void CAppManagerActor::fp_OnAppUpdateInfoChange()
	{
		TCVector<TCSharedPointerSupportWeak<COnAppUpdateInfoChange>> ToProcess;
		for (auto &pOnChange : mp_OnAppUpdateInfoChange)
			ToProcess.f_Insert(pOnChange);

		for (auto &pOnChange : ToProcess)
			pOnChange->m_fOnChanged();
	}

	TCFuture<void> CAppManagerActor::fp_NewRemoteAppManager(CStr _HostID, TCDistributedActor<CAppManagerCoordinationInterface> _Actor)
	{
		CStr HostID = fg_Move(_HostID);

		// Drop late change notifications after a peer disconnects. Recreating the peer entry would make coordination treat it as connected
		// again.
		auto Subscription = co_await _Actor.f_CallActor(&CAppManagerCoordinationInterface::f_SubscribeToAppChanges)
			(
				g_ActorFunctor / [this, HostID, AllowDestroy = g_AllowWrongThreadDestroy](TCVector<CAppManagerCoordinationInterface::CAppChange> _Changes, bool _bInitial) -> TCFuture<void>
				{
					auto *pRemoteAppManager = mp_RemoteAppManagerState.f_FindEqual(HostID);
					if (!pRemoteAppManager || !pRemoteAppManager->m_Actor)
						co_return {};

					auto &RemoteAppManager = *pRemoteAppManager;
					TCMap<CRemoteApplicationKey, TCSet<CStr>> NewKnownHosts;

					if (_bInitial)
					{
						RemoteAppManager.f_Clear();
						RemoteAppManager.m_bInitialStateReceived = true;
					}

					for (auto &Change : _Changes)
					{
						switch (Change.f_GetTypeID())
						{
						case CAppManagerCoordinationInterface::EAppChange_Update:
							{
								auto &ChangeData = Change.f_Get<CAppManagerCoordinationInterface::EAppChange_Update>();
								RemoteAppManager.m_AppInfos[ChangeData.m_Application].m_AppInfo = ChangeData;

								fp_AddKnownHost(CRemoteApplicationKey{ChangeData}, HostID, NewKnownHosts);
								break;
							}
						case CAppManagerCoordinationInterface::EAppChange_Remove:
							{
								auto &ChangeData = Change.f_Get<CAppManagerCoordinationInterface::EAppChange_Remove>();
								RemoteAppManager.m_AppInfos.f_Remove(ChangeData.m_Application);
								break;
							}
						case CAppManagerCoordinationInterface::EAppChange_AddKnownHosts:
							{
								auto &ChangeData = Change.f_Get<CAppManagerCoordinationInterface::EAppChange_AddKnownHosts>();

								CRemoteApplicationKey RemoteKey;
								RemoteKey.m_Group = ChangeData.m_Group;
								RemoteKey.m_VersionManagerApplication = ChangeData.m_VersionManagerApplication;

								if (!RemoteKey.f_TracksKnownHosts())
									break;

								// Merge the hosts peers advertise. A peer can learn membership while disconnected and share it after
								// reconnecting. A peer that missed a removal can also advertise the retired host again.
								for (auto &KnownHost : ChangeData.m_KnownHosts)
								{
									RemoteAppManager.m_KnownApplications[RemoteKey][KnownHost];
									fp_AddKnownHost(RemoteKey, KnownHost, NewKnownHosts);
								}
								break;
							}
						case CAppManagerCoordinationInterface::EAppChange_RemoveKnownHosts:
							{
								auto &ChangeData = Change.f_Get<CAppManagerCoordinationInterface::EAppChange_RemoveKnownHosts>();

								CRemoteApplicationKey RemoteKey;
								RemoteKey.m_Group = ChangeData.m_Group;
								RemoteKey.m_VersionManagerApplication = ChangeData.m_VersionManagerApplication;

								auto *pKnownHosts = RemoteAppManager.m_KnownApplications.f_FindEqual(RemoteKey);
								if (!pKnownHosts)
									break;

								for (auto &KnownHost : ChangeData.m_KnownHosts)
									pKnownHosts->f_Remove(KnownHost);

								if (pKnownHosts->f_IsEmpty())
									RemoteAppManager.m_KnownApplications.f_Remove(RemoteKey);
								break;
							}
						}
					}

					fp_PublishNewKnownHosts(NewKnownHosts);

					fp_OnAppUpdateInfoChange();
					co_return {};
				}
			)
		;

		if (auto *pRemoteAppManager = mp_RemoteAppManagerState.f_FindEqual(HostID))
			pRemoteAppManager->m_OnChangeSubscription = fg_Move(Subscription);

		co_return {};
	}

	auto CAppManagerActor::CAppManagerCoordinationInterfaceImplementation::f_SubscribeToAppChanges
		(
			TCActorFunctorWithID<TCFuture<void> (TCVector<CAppChange> _Changes, bool _bInitial)> _fOnChange
		)
		-> TCFuture<TCActorSubscriptionWithID<>>
	{
		auto pThis = m_pThis;
		CStr CallingHostID = fg_GetCallingHostID();

		auto &RemoteAppManager = pThis->mp_RemoteAppManagerState[CallingHostID];
		RemoteAppManager.m_fOnChange = fg_Move(_fOnChange);
		umint SubscriptionSequence = ++pThis->mp_iLastCoordinationSubscription;
		RemoteAppManager.m_iOnChangeSubscriptionSequence = SubscriptionSequence;

		// Applications and guests can call this too. A subscriber gets the applications when it is trusted as an AppManager that coordinates updates with this one.
		if (pThis->fp_IsCoordinatingAppManager(RemoteAppManager))
			pThis->fp_SendInitialInfoToRemoteAppManager(RemoteAppManager);

		co_return g_ActorSubscription / [pThis, CallingHostID, SubscriptionSequence]() -> TCFuture<void>
			{
				auto *pRemoteAppManager = pThis->mp_RemoteAppManagerState.f_FindEqual(CallingHostID);
				if (!pRemoteAppManager || pRemoteAppManager->m_iOnChangeSubscriptionSequence != SubscriptionSequence)
					co_return {};

				auto fOnChange = fg_Move(pRemoteAppManager->m_fOnChange);
				if (!pRemoteAppManager->m_Actor)
					pThis->mp_RemoteAppManagerState.f_Remove(pRemoteAppManager);

				co_await fg_Move(fOnChange).f_Destroy();

				co_return {};
			}
		;
	}

	TCFuture<void> CAppManagerActor::CAppManagerCoordinationInterfaceImplementation::f_RemoveKnownHost(CStr _Group, CStr _Application, CStr _HostID)
	{
		auto pThis = m_pThis;

		auto *pRemoteAppManager = pThis->mp_RemoteAppManagerState.f_FindEqual(fg_GetCallingHostID());
		if (!pRemoteAppManager || !pThis->fp_IsCoordinatingAppManager(*pRemoteAppManager))
			co_return DMibErrorInstance("Only AppManagers that coordinate updates with this one can remove its known hosts");

		co_await pThis->fp_RemoveKnownHost(CKnownHostRemoval{.m_Group = fg_Move(_Group), .m_Application = fg_Move(_Application), .m_HostID = fg_Move(_HostID)});

		co_return {};
	}

	TCFuture<bool> CAppManagerActor::CAppManagerCoordinationInterfaceImplementation::f_HasKnownHost(CStr _Group, CStr _Application, CStr _HostID)
	{
		auto *pRemoteAppManager = m_pThis->mp_RemoteAppManagerState.f_FindEqual(fg_GetCallingHostID());
		if (!pRemoteAppManager || !m_pThis->fp_IsCoordinatingAppManager(*pRemoteAppManager))
			co_return DMibErrorInstance("Only AppManagers that coordinate updates with this one can ask for its known hosts");

		co_return m_pThis->fp_HasKnownHost(CKnownHostRemoval{.m_Group = fg_Move(_Group), .m_Application = fg_Move(_Application), .m_HostID = fg_Move(_HostID)});
	}

	// Run --remove-known-host for decommissioned hosts while the participating AppManagers are connected. Removing a live member could let
	// coordinated updates proceed without it.
	CStr CAppManagerActor::fp_CheckKnownHostDecommissioned(CKnownHostRemoval const &_Removal) const
	{
		auto &HostID = _Removal.m_HostID;

		if (HostID == mp_State.m_HostID)
		{
			for (auto &pApplication : mp_Applications)
			{
				CRemoteApplicationKey RemoteKey{pApplication->m_Settings};
				if (RemoteKey.f_TracksKnownHosts() && _Removal.f_Matches(RemoteKey))
					return "Host '{}' is this AppManager, which still runs application '{}' in update group '{}'"_f << HostID << pApplication->m_Name << RemoteKey.m_Group;
			}

			// Connected peers would refuse to remove this host. Subscribers without a coordination actor do not maintain its known-host
			// membership.
			for (auto &RemoteAppManager : mp_RemoteAppManagerState)
			{
				if (RemoteAppManager.m_Actor)
					return "Host '{}' is this AppManager, which is connected to AppManager '{}'"_f << HostID << RemoteAppManager.f_GetHostID();
			}

			return {};
		}

		auto *pRemoteAppManager = mp_RemoteAppManagerState.f_FindEqual(HostID);
		if (!pRemoteAppManager)
			return {};

		if (pRemoteAppManager->m_Actor || pRemoteAppManager->m_fOnChange)
			return "Host '{}' is connected to AppManager '{}', so it hasn't been taken out of service"_f << HostID << mp_State.m_HostID;

		for (auto &AppInfo : pRemoteAppManager->m_AppInfos)
		{
			CRemoteApplicationKey RemoteKey{AppInfo.m_AppInfo};
			if (_Removal.f_Matches(RemoteKey))
			{
				return "Host '{}' still reports application '{}' in update group '{}' to AppManager '{}'"_f
					<< HostID
					<< pRemoteAppManager->m_AppInfos.fs_GetKey(AppInfo)
					<< RemoteKey.m_Group
					<< mp_State.m_HostID
				;
			}
		}

		return {};
	}

	TCFuture<void> CAppManagerActor::fp_RemoveKnownHost(CKnownHostRemoval _Removal)
	{
		if (mp_State.m_bStoppingApp)
			co_return DMibErrorInstance("Cannot remove known hosts while AppManager is shutting down");

		if (CStr Error = fp_CheckKnownHostDecommissioned(_Removal); !Error.f_IsEmpty())
			co_return DMibErrorInstance(Error);

		auto &HostID = _Removal.m_HostID;

		TCSet<CRemoteApplicationKey> RemoveFrom;
		for (auto &KnownHosts : mp_KnownRemoteApplications)
		{
			auto &RemoteKey = mp_KnownRemoteApplications.fs_GetKey(KnownHosts);
			if (KnownHosts.f_FindEqual(HostID) && _Removal.f_Matches(RemoteKey))
				RemoveFrom[RemoteKey];
		}

		TCVector<CAppManagerCoordinationInterface::CAppChange> Changes;
		for (auto &RemoteKey : RemoveFrom)
		{
			fp_RemoveRemoteKnownHost(RemoteKey, HostID);

			auto &Change = Changes.f_Insert().f_Set<CAppManagerCoordinationInterface::EAppChange_RemoveKnownHosts>();
			Change.m_Group = RemoteKey.m_Group;
			Change.m_VersionManagerApplication = RemoteKey.m_VersionManagerApplication;
			Change.m_KnownHosts[HostID];
		}

		if (!Changes.f_IsEmpty())
			fp_BroadcastRemoteAppChanges(Changes);

		// Clear cached peer membership as well as local membership so a waiting update can recheck immediately without waiting for remote
		// notification.
		bool bRemovedRecorded = false;
		for (auto &RemoteAppManager : mp_RemoteAppManagerState)
		{
			for (auto iKnownHosts = RemoteAppManager.m_KnownApplications.f_GetIterator(); iKnownHosts;)
			{
				if (_Removal.f_Matches(iKnownHosts.f_GetKey()) && iKnownHosts->f_Remove(HostID))
				{
					bRemovedRecorded = true;
					if (iKnownHosts->f_IsEmpty())
					{
						iKnownHosts.f_Remove();
						continue;
					}
				}
				++iKnownHosts;
			}
		}

		if (!RemoveFrom.f_IsEmpty() || bRemovedRecorded)
			fp_OnAppUpdateInfoChange();

		// Wait for the save even when the host is already absent. A previous command may have changed the in-memory state before its save
		// finished.
		co_await (mp_State.m_StateDatabase.f_Save() % "Failed to save the removed known host");

		co_return {};
	}

	bool CAppManagerActor::fp_HasKnownHost(CKnownHostRemoval const &_Removal) const
	{
		for (auto &KnownHosts : mp_KnownRemoteApplications)
		{
			if (KnownHosts.f_FindEqual(_Removal.m_HostID) && _Removal.f_Matches(mp_KnownRemoteApplications.fs_GetKey(KnownHosts)))
				return true;
		}

		return false;
	}

	void CAppManagerActor::fp_RemoveRemoteKnownHost(CRemoteApplicationKey const &_RemoteKey, CStr const &_HostID)
	{
		auto *pKnownHosts = mp_KnownRemoteApplications.f_FindEqual(_RemoteKey);
		if (pKnownHosts && pKnownHosts->f_Remove(_HostID) && pKnownHosts->f_IsEmpty())
			mp_KnownRemoteApplications.f_Remove(_RemoteKey);

		if (auto *pKnownState = mp_State.m_StateDatabase.m_Data.f_GetMember("KnownRemoteApplications", EJsonType_Object))
			fg_RemoveStateHost(*pKnownState, _RemoteKey.m_Group, _RemoteKey.m_VersionManagerApplication, _HostID);
	}

	void CAppManagerActor::CRemoteAppManager::f_Clear()
	{
		m_KnownApplications.f_Clear();
		m_AppInfos.f_Clear();
	}

	bool CAppManagerActor::CKnownHostRemoval::f_Matches(CRemoteApplicationKey const &_RemoteKey) const
	{
		return (m_Group.f_IsEmpty() || _RemoteKey.m_Group == m_Group) && (m_Application.f_IsEmpty() || _RemoteKey.m_VersionManagerApplication == m_Application);
	}

	EDistributedAppUpdateType CAppManagerActor::CApplication::f_GetUpdateType(bool _bBypassCoordination) const
	{
		if (_bBypassCoordination)
			return EDistributedAppUpdateType_Independent;

		if (m_Settings.m_bSelfUpdateSource)
			return EDistributedAppUpdateType_OneAtATime;

		return m_RegisterInfo.m_UpdateType;
	}

	TCFuture<void> CAppManagerActor::fp_SetApplicationSensorStatus(TCSharedPointer<CApplication> _pApplication, CStr _LaunchStatus, CAppManagerInterface::EStatusSeverity _Severity)
	{
		if (!mp_bEnableApplicationStatusSensors)
			co_return {};

		auto OnResume = co_await fg_OnResume
			(
				[_pApplication]() -> CExceptionPointer
				{
					if (_pApplication->m_bDeleted)
						return DMibErrorInstance("Application was deleted");

					return nullptr;
				}
			)
		;

		if (!_pApplication->m_StatusSensorReporter.m_fReportReadings)
		{
			auto SequenceSubscription = co_await _pApplication->m_StatusSensorReporterSequencer.f_Sequence();
			if (!_pApplication->m_StatusSensorReporter.m_fReportReadings)
			{
				CDistributedAppSensorReporter::CSensorInfo SensorInfo;
				SensorInfo.m_Identifier = "org.malterlib.appmanager.application.status";
				SensorInfo.m_Name = "Application Status";
				SensorInfo.m_IdentifierScope = _pApplication->m_Name;
				SensorInfo.m_Type = NConcurrency::CDistributedAppSensorReporter::ESensorDataType_Status;

				_pApplication->m_StatusSensorReporter = co_await fp_OpenSensorReporter(fg_Move(SensorInfo));
			}
		}

		if (!_pApplication->m_StatusSensorReporter.m_fReportReadings)
			co_return {};

		auto NewStatus = CDistributedAppSensorReporter::CStatus
			{
				.m_Severity = [&]
				{
					switch (_Severity)
					{
					case CAppManagerInterface::EStatusSeverity_None: return CDistributedAppSensorReporter::EStatusSeverity_Ok;
					case CAppManagerInterface::EStatusSeverity_Warning:
						{
							if (_pApplication->m_LastReporterSensorStatus)
								return fg_Max(_pApplication->m_LastReporterSensorStatus->m_Severity, CDistributedAppSensorReporter::EStatusSeverity_Info);

							return CDistributedAppSensorReporter::EStatusSeverity_Info;
						}
					case CAppManagerInterface::EStatusSeverity_Error: return CDistributedAppSensorReporter::EStatusSeverity_Error;
					}

					return CDistributedAppSensorReporter::EStatusSeverity_Info;
				}
				()
				, .m_Description = _LaunchStatus
			}
		;

		if (_pApplication->m_LastReporterSensorStatus && NewStatus == *_pApplication->m_LastReporterSensorStatus)
			co_return {};

		_pApplication->m_LastReporterSensorStatus = NewStatus;

		TCVector<CDistributedAppSensorReporter::CSensorReading> Readings;
		Readings.f_Insert().m_Data = fg_Move(NewStatus);

		co_await _pApplication->m_StatusSensorReporter.m_fReportReadings(fg_Move(Readings));

		co_return {};
	}

	void CAppManagerActor::fp_SetAppLaunchStatus(TCSharedPointer<CApplication> const &_pApplication, CStr const &_LaunchStatus, CAppManagerInterface::EStatusSeverity _Severity)
	{
		_pApplication->m_LaunchStatus = _LaunchStatus;
		_pApplication->m_LaunchStatusSeverity = _Severity;

		if (mp_pEnvironmentAgent && _pApplication->m_bEphemeral)
		{
			CAppManagerEnvironmentInterface::CApplicationStateChange Change;
			Change.m_Application = _pApplication->m_Name;
			Change.m_Status = _LaunchStatus;
			Change.m_StatusSeverity = _Severity;

			mp_pEnvironmentAgent->f_ForwardApplicationStateChange(fg_Move(Change));
		}
		else
		{
			// Use the host's application status sensor for an environment launch so the agent does not report a duplicate.
			fp_SetApplicationSensorStatus(_pApplication, _LaunchStatus, _Severity) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to report application sensor status");
		}

		fp_SendAppChange_Status(*_pApplication);
	}

	CAppManagerCoordinationInterface::CAppInfo CAppManagerActor::CApplication::f_GetRemoteAppInfo() const
	{
		CAppManagerCoordinationInterface::CAppInfo AppInfo;
		AppInfo.m_Group = m_Settings.m_UpdateGroup;
		AppInfo.m_VersionManagerApplication = m_Settings.m_VersionManagerApplication;
		AppInfo.m_VersionID = m_LastInstalledVersionFinished;
		AppInfo.m_VersionTime = m_LastInstalledVersionInfoFinished.m_Time;
		AppInfo.m_FailedVersionID = m_LastFailedInstalledVersion;
		AppInfo.m_FailedVersionTime = m_LastFailedInstalledVersionTime;
		AppInfo.m_FailedVersionRetrySequence = m_LastFailedInstalledVersionRetrySequence;
		AppInfo.m_UpdateStage = m_UpdateStage;
		AppInfo.m_WantUpdateStage = m_WantUpdateStage;
		AppInfo.m_UpdateType = f_GetUpdateType(false);
		AppInfo.m_UpdateStartSequence = m_UpdateStartSequence;
		AppInfo.m_bAutoUpdate = m_Settings.m_bAutoUpdate;
		return AppInfo;
	}

	void CAppManagerActor::fp_AddKnownHost(CRemoteApplicationKey const &_RemoteKey, CStr const &_HostID, TCMap<CRemoteApplicationKey, TCSet<CStr>> &o_NewKnownHosts)
	{
		if (!_RemoteKey.f_TracksKnownHosts())
			return;

		if (mp_KnownRemoteApplications[_RemoteKey](_HostID).f_WasCreated())
			o_NewKnownHosts[_RemoteKey][_HostID];
	}

	void CAppManagerActor::fp_AddKnownHost(CRemoteApplicationKey const &_RemoteKey, CStr const &_HostID)
	{
		TCMap<CRemoteApplicationKey, TCSet<CStr>> NewKnownHosts;
		fp_AddKnownHost(_RemoteKey, _HostID, NewKnownHosts);
		fp_PublishNewKnownHosts(NewKnownHosts);
	}

	void CAppManagerActor::fp_PublishNewKnownHosts(TCMap<CRemoteApplicationKey, TCSet<CStr>> const &_NewKnownHosts)
	{
		if (_NewKnownHosts.f_IsEmpty())
			return;

		TCVector<CAppManagerCoordinationInterface::CAppChange> Changes;
		auto &KnownHostsState = mp_State.m_StateDatabase.m_Data["KnownRemoteApplications"];

		for (auto &KnownHosts : _NewKnownHosts)
		{
			auto &RemoteKey = _NewKnownHosts.fs_GetKey(KnownHosts);

			auto &Change = Changes.f_Insert().f_Set<CAppManagerCoordinationInterface::EAppChange_AddKnownHosts>();
			Change.m_Group = RemoteKey.m_Group;
			Change.m_VersionManagerApplication = RemoteKey.m_VersionManagerApplication;
			Change.m_KnownHosts = KnownHosts;

			auto &ApplicationState = KnownHostsState[RemoteKey.m_Group][RemoteKey.m_VersionManagerApplication];
			for (auto &KnownHost : KnownHosts)
				ApplicationState[KnownHost] = true;
		}

		fp_BroadcastRemoteAppChanges(Changes);

		// The save can be interrupted at shutdown. A peer that still remembers these hosts can advertise them again after reconnecting.
		fp_SaveStateDatabase() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to save known hosts");
	}

	// The state of a remote AppManager can keep its actor for a while after the trust was removed, so ask the subscription
	bool CAppManagerActor::fp_IsCoordinatingAppManager(CRemoteAppManager const &_AppManager) const
	{
		return _AppManager.m_Actor && mp_RemoteAppManagers.m_Actors.f_FindEqual(_AppManager.m_Actor);
	}

	void CAppManagerActor::fp_BroadcastRemoteAppChange(CAppManagerCoordinationInterface::CAppChange &&_Change)
	{
		TCVector<CAppManagerCoordinationInterface::CAppChange> Changes;
		Changes.f_Insert(fg_Move(_Change));

		fp_BroadcastRemoteAppChanges(Changes);
	}

	void CAppManagerActor::fp_BroadcastRemoteAppChanges(TCVector<CAppManagerCoordinationInterface::CAppChange> const &_Changes)
	{
		for (auto &RemoteAppManager : mp_RemoteAppManagerState)
		{
			if (!RemoteAppManager.m_fOnChange || !fp_IsCoordinatingAppManager(RemoteAppManager))
				continue;
			RemoteAppManager.m_fOnChange(_Changes, false).f_DiscardResult();
		}
	}

	void CAppManagerActor::fp_SendAppToRemoteAppManagers(TCSharedPointer<CApplication> const &_pApplication)
	{
		auto &Application = *_pApplication;
		CAppManagerCoordinationInterface::CAppChange_Update Change;
		Change.m_Application = Application.m_Name;
		Change = Application.f_GetRemoteAppInfo();

		CRemoteApplicationKey RemoteKey{Change};

		fp_BroadcastRemoteAppChange(fg_Move(Change));

		fp_AddKnownHost(RemoteKey, mp_State.m_HostID);
	}

	void CAppManagerActor::fp_SendRemovedAppToRemoteAppManagers(TCSharedPointer<CApplication> const &_pApplication)
	{
		auto &Application = *_pApplication;
		CAppManagerCoordinationInterface::CAppChange_Remove Change;
		Change.m_Application = Application.m_Name;

		fp_BroadcastRemoteAppChange(fg_Move(Change));
	}

	void CAppManagerActor::fp_OnAppUpdateInfoChange(TCSharedPointer<CApplication> const &_pApplication)
	{
		if (!_pApplication->m_bDeleted)
			fp_SendAppToRemoteAppManagers(_pApplication);

		fp_OnAppUpdateInfoChange(); // Process our own changes
	}

	void CAppManagerActor::fp_SendInitialInfoToRemoteAppManager(CRemoteAppManager &_AppManager)
	{
		DRequire(_AppManager.m_fOnChange);
		TCVector<CAppManagerCoordinationInterface::CAppChange> Changes;

		for (auto &pApplication : mp_Applications)
		{
			auto &Application = *pApplication;
			if (Application.m_Settings.m_VersionManagerApplication.f_IsEmpty())
				continue;

			auto &Change = Changes.f_Insert().f_Set<CAppManagerCoordinationInterface::EAppChange_Update>();
			Change.m_Application = Application.m_Name;
			Change = Application.f_GetRemoteAppInfo();
		}

		for (auto &KnownHosts : mp_KnownRemoteApplications)
		{
			auto &RemoteKey = mp_KnownRemoteApplications.fs_GetKey(KnownHosts);

			auto &Change = Changes.f_Insert().f_Set<CAppManagerCoordinationInterface::EAppChange_AddKnownHosts>();
			Change.m_Group = RemoteKey.m_Group;
			Change.m_VersionManagerApplication = RemoteKey.m_VersionManagerApplication;
			Change.m_KnownHosts = KnownHosts;
		}

		_AppManager.m_fOnChange(fg_Move(Changes), true).f_DiscardResult();
	}
}
