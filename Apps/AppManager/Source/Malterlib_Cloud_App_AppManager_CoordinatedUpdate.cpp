// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/ConcurrencyManager>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<uint32> CAppManagerActor::fp_CommandLine_RemoveKnownHost(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto CallingHostInfo = fg_GetCallingHostInfo();
		auto Auditor = f_Auditor({}, CallingHostInfo);
		CKnownHostRemoval Removal{.m_Group = _Params["Group"].f_String(), .m_Application = _Params["Application"].f_String(), .m_HostID = _Params["HostID"].f_String()};

		// A removed host no longer holds coordinated updates, and the removal is forwarded to the connected AppManagers under this one's identity.
		TCVector<CStr> Permissions = {"AppManager/CommandAll", "AppManager/Command/KnownHostRemove"};
		bool bHasPermission = co_await (mp_Permissions.f_HasPermission("Remove known host in AppManager", Permissions, CallingHostInfo) % "Permission denied removing known host" % Auditor);
		if (!bHasPermission)
			co_return Auditor.f_AccessDenied("(Known host remove)", Permissions);

		// Environment agents don't take part in coordinated updates.
		if (!mp_AppManagerCoordinationInterface.m_pActor || mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("Known hosts are only kept by a running host AppManager");

		if (CStr Error = fp_CheckKnownHostDecommissioned(Removal); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		// The peers are the AppManagers whose coordination actor the trust gives this one. Other subscribers to the app changes, such as environment
		// agents, don't coordinate updates with it, and the involved AppManagers are connected to each other when the command runs.
		TCMap<CStr, TCDistributedActor<CAppManagerCoordinationInterface>> RemoteAppManagers;
		for (auto &RemoteAppManager : mp_RemoteAppManagerState)
		{
			if (RemoteAppManager.m_Actor)
				RemoteAppManagers[RemoteAppManager.f_GetHostID()] = RemoteAppManager.m_Actor;
		}

		TCFutureMap<CStr, void> RemoveResults;
		for (auto &Actor : RemoteAppManagers)
		{
			auto &RemoteHostID = RemoteAppManagers.fs_GetKey(Actor);
			Actor.f_CallActor(&CAppManagerCoordinationInterface::f_RemoveKnownHost)
				(Removal.m_Group, Removal.m_Application, Removal.m_HostID)
				.f_Timeout(60.0, "Timed out waiting for AppManager '{}' to remove the known host"_f << RemoteHostID)
				> RemoveResults[RemoteHostID]
			;
		}
		fp_RemoveKnownHost(Removal) > RemoveResults[mp_State.m_HostID];

		auto Removed = co_await fg_AllDoneWrapped(RemoveResults);

		// The removal relies on the AppManagers that should drop the host being connected to each other and on no change that adds the host being on
		// its way. Instead of guarding against what breaks that, the AppManagers are asked whether they still list the host, and the command
		// reports the ones that do or that can't be asked, so that it can be run again for them.
		TCFutureMap<CStr, bool> CheckResults;
		for (auto &Actor : RemoteAppManagers)
		{
			auto &RemoteHostID = RemoteAppManagers.fs_GetKey(Actor);
			Actor.f_CallActor(&CAppManagerCoordinationInterface::f_HasKnownHost)
				(Removal.m_Group, Removal.m_Application, Removal.m_HostID)
				.f_Timeout(60.0, "Timed out asking AppManager '{}' for its known hosts"_f << RemoteHostID)
				> CheckResults[RemoteHostID]
			;
		}

		auto Checked = co_await fg_AllDoneWrapped(CheckResults);

		// The error names every AppManager that the command has to be run again for.
		CStr Errors;
		TCVector<CStr> RemovedOn;
		for (auto &Result : Removed)
		{
			auto &AppManagerHostID = Removed.fs_GetKey(Result);
			if (Result)
				RemovedOn.f_Insert(AppManagerHostID);
			else
				fg_AddStrSep(Errors, "AppManager '{}' failed to remove the known host: {}"_f << AppManagerHostID << Result.f_GetExceptionStr(), "\n");
		}

		if (fp_HasKnownHost(Removal))
			fg_AddStrSep(Errors, "AppManager '{}' still lists host '{}' as a known host"_f << mp_State.m_HostID << Removal.m_HostID, "\n");

		for (auto &Result : Checked)
		{
			auto &AppManagerHostID = Checked.fs_GetKey(Result);
			if (!Result)
				fg_AddStrSep(Errors, "AppManager '{}' couldn't be asked whether it still lists the known host: {}"_f << AppManagerHostID << Result.f_GetExceptionStr(), "\n");
			else if (*Result)
				fg_AddStrSep(Errors, "AppManager '{}' still lists host '{}' as a known host"_f << AppManagerHostID << Removal.m_HostID, "\n");
		}

		if (!Errors.f_IsEmpty())
			co_return Auditor.f_Exception(Errors);

		*_pCommandLine += "Removed known host '{}' on AppManagers {vs}\n"_f << Removal.m_HostID << RemovedOn;

		co_return 0;
	}

	static bool fg_IsSameVersion(CVersionManager::CVersionIDAndPlatform const &_Left, CTime const &_LeftTime, CVersionManager::CVersionIDAndPlatform const &_Right, CTime const &_RightTime)
	{
		if (_Left.m_VersionID != _Right.m_VersionID)
			return false;
		if (!_LeftTime.f_IsValid() || !_RightTime.f_IsValid())
			return true;
		return _LeftTime == _RightTime;
	}

	struct CAppManagerActor::CFirstApplicationUpdate
	{
		void f_AddApplication(EUpdateStage _WantUpdateState, uint64 _UpdateStartSequence, CRemoteApplicationWithTypeKey const &_RemoteKey);

		bool f_IsValid() const;

		CRemoteApplicationWithTypeKey m_RemoteKey;
		uint64 m_UpdateStartSequence = TCLimitsInt<uint64>::mc_Max;
		bool m_bInProgress = false;
	};

	void CAppManagerActor::CFirstApplicationUpdate::f_AddApplication(EUpdateStage _WantUpdateState, uint64 _UpdateStartSequence, CRemoteApplicationWithTypeKey const &_RemoteKey)
	{
		if (_WantUpdateState >= EUpdateStage::EUpdateStage_SyncStart && _WantUpdateState != EUpdateStage::EUpdateStage_Failed && _WantUpdateState != EUpdateStage::EUpdateStage_Finished)
		{
			bool bInProgress = _WantUpdateState > EUpdateStage::EUpdateStage_SyncStart;
			if ((!m_bInProgress && _UpdateStartSequence < m_UpdateStartSequence) || bInProgress)
			{
				m_bInProgress = bInProgress;
				m_RemoteKey = _RemoteKey;
				m_UpdateStartSequence = _UpdateStartSequence;
			}
		}
	}

	bool CAppManagerActor::CFirstApplicationUpdate::f_IsValid() const
	{
		return m_UpdateStartSequence != TCLimitsInt<uint64>::mc_Max;
	}

#define DDebugAppTurnUpdateLogic 0

	TCFuture<void> CAppManagerActor::fp_Coordination_WaitForOurAppsTurnToUpdate(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		CRemoteApplicationWithTypeKey OurRemoteKey{*_pState->m_pApplication, _pState->m_bBypassCoordination};

		_pState->m_fOnInfo(fg_Format("Waiting for our apps '{}' turn to update", OurRemoteKey));

		co_await fp_Coordination_WaitForAllToReachWantUpdateStage
			(
				_pState
				, EUpdateStage::EUpdateStage_SyncStart
				, 60.0 * 60.0
				, EWaitStageFlag_None
				, [=, this]() -> bool
				{
					TCMap<CRemoteApplicationWithTypeKey, zmint> WinningApplications;
					TCSet<CRemoteApplicationWithTypeKey> InProgressApplications;
#if DDebugAppTurnUpdateLogic > 1
					TCVector<CStr> ApplicationInfos;
#endif
					{
						CFirstApplicationUpdate FirstApplication;
						for (auto &pApplication : mp_Applications)
						{
							auto &Application = *pApplication;
							FirstApplication.f_AddApplication
								(
									Application.m_WantUpdateStage
									, Application.m_UpdateStartSequence
									, CRemoteApplicationWithTypeKey(Application, _pState->m_bBypassCoordination && pApplication == _pState->m_pApplication)
								)
							;
#if DDebugAppTurnUpdateLogic > 1
							ApplicationInfos.f_Insert
								(
									fg_Format
									(
										"{}:{}:{}:{}-{}"
										, mp_State.m_HostID
										, CAppManagerInterface::fs_UpdateStageToStr(Application.m_WantUpdateStage)
										, Application.m_UpdateStartSequence
										, CRemoteApplicationWithTypeKey(Application, _pState->m_bBypassCoordination && pApplication == _pState->m_pApplication)
										, Application.m_Name
									)
								)
							;
#endif
						}

						if (FirstApplication.f_IsValid())
						{
							++WinningApplications[FirstApplication.m_RemoteKey];
							if (FirstApplication.m_bInProgress)
								InProgressApplications[FirstApplication.m_RemoteKey];
						}
					}

					for (auto &RemoteAppManager : mp_RemoteAppManagerState)
					{
						CFirstApplicationUpdate FirstApplication;
						for (auto &AppInfo : RemoteAppManager.m_AppInfos)
						{
							FirstApplication.f_AddApplication
								(
									AppInfo.m_AppInfo.m_WantUpdateStage
									, AppInfo.m_AppInfo.m_UpdateStartSequence
									, CRemoteApplicationWithTypeKey(AppInfo.m_AppInfo, false)
								)
							;
#if DDebugAppTurnUpdateLogic > 1
							ApplicationInfos.f_Insert
								(
									fg_Format
									(
										"{}:{}:{}:{}-{}"
										, RemoteAppManager.m_AppInfos.fs_GetKey(AppInfo)
										, CAppManagerInterface::fs_UpdateStageToStr(AppInfo.m_AppInfo.m_WantUpdateStage)
										, AppInfo.m_AppInfo.m_UpdateStartSequence
										, CRemoteApplicationWithTypeKey(AppInfo.m_AppInfo, false)
										, RemoteAppManager.m_AppInfos.fs_GetKey(AppInfo)
									)
								)
							;
#endif
						}

						if (FirstApplication.f_IsValid())
						{
							++WinningApplications[FirstApplication.m_RemoteKey];
							if (FirstApplication.m_bInProgress)
								InProgressApplications[FirstApplication.m_RemoteKey];
						}
					}

					if (!InProgressApplications.f_IsEmpty())
					{
						for (auto iApplication = WinningApplications.f_GetIterator(); iApplication;)
						{
							if (!InProgressApplications.f_FindEqual(iApplication.f_GetKey()))
							{
								iApplication.f_Remove();
								continue;
							}
							++iApplication;
						}
					}

#if DDebugAppTurnUpdateLogic > 1
					DMibConOut
						(
							"[{}, {a-,sj20}, {a-,sj8}] # {vs} - {vs} - {vs}\n"
							, this
							, OurRemoteKey
							, _pState->m_pApplication->m_Name
							, InProgressApplications
							, WinningApplications
							, ApplicationInfos
						)
					;
#endif
					auto *pWinning = WinningApplications.f_FindSmallest();
					if (!pWinning)
						return false;

					if (WinningApplications.fs_GetKey(*pWinning) == OurRemoteKey)
					{
#if DDebugAppTurnUpdateLogic > 0
						DMibConOut("[{}, {a-,sj20}, {a-,sj8}] # UPDATE\n", this, OurRemoteKey, _pState->m_pApplication->m_Name);
#endif
						_pState->m_fOnInfo(fg_Format("Our apps '{}' turn to update", OurRemoteKey));
						return true;
					}
					return false;
				}
			)
		;

		co_return {};
	}

	auto CAppManagerActor::fp_Coordination_WaitForAllToReachWantUpdateStage
		(
			TCSharedPointerSupportWeak<CUpdateApplicationState> _pState
			, EUpdateStage _Stage
			, fp64 _Timeout
			, EWaitStageFlag _Flags
			, TCFunctionMutable<bool ()> _fEvalState
		)
		-> TCFuture<void>
	{
		CRemoteApplicationWithTypeKey RemoteKey(*_pState->m_pApplication, _pState->m_bBypassCoordination);

		if (!_fEvalState)
			_pState->m_fOnInfo(fg_Format("Waiting for all before starting stage '{}'", CAppManagerInterface::fs_UpdateStageToStr(_Stage)));

		co_await fp_Coordination_WaitForState
			(
				_pState
				, _Timeout
				, [=, this](TCPromise<void> &o_Promise) mutable -> bool
				{
					bool bAllInStage = true;

					if (RemoteKey.m_UpdateType != EDistributedAppUpdateType_Independent)
					{
						auto fCheckStageCondition = [&](EUpdateStage _CurrentStage, CVersionManager::CVersionIDAndPlatform const &_CurrentVersionID, CTime const &_CurrentVersionTime)
							{
								if (fg_IsSameVersion(_CurrentVersionID, _CurrentVersionTime, _pState->m_VersionID, _pState->m_VersionTime))
									return true; // Already installed this version

								if (_Flags & EWaitStageFlag_DisallowInProgressStates)
								{
									if (_CurrentStage > EUpdateStage::EUpdateStage_SyncStart)
										return false;
								}
								if (_CurrentStage < _Stage)
									return false;
								return true;
							}
						;

						for (auto &RemoteAppManager : mp_RemoteAppManagerState)
						{
							for (auto &AppInfo : RemoteAppManager.m_AppInfos)
							{
								if (!AppInfo.m_AppInfo.m_bAutoUpdate)
									continue;
								if (RemoteKey != CRemoteApplicationWithTypeKey(AppInfo.m_AppInfo, false))
									continue;
								if (!fCheckStageCondition(AppInfo.m_AppInfo.m_WantUpdateStage, AppInfo.m_AppInfo.m_VersionID, AppInfo.m_AppInfo.m_VersionTime))
									bAllInStage = false;
							}
						}

						// We might have several local applications with the same version manager application, so check locals as well
						for (auto &pApplication : mp_Applications)
						{
							auto &Application = *pApplication;

							if (!Application.m_Settings.m_bAutoUpdate)
								continue;

							if (RemoteKey != CRemoteApplicationWithTypeKey(Application, _pState->m_bBypassCoordination && pApplication == _pState->m_pApplication))
								continue;
							if (!fCheckStageCondition(Application.m_WantUpdateStage, Application.m_LastInstalledVersionFinished, Application.m_LastInstalledVersionInfoFinished.m_Time))
								bAllInStage = false;
						}
					}

					if (bAllInStage)
					{
						if (_fEvalState && !_fEvalState())
							return false;
						if (!_fEvalState)
							_pState->m_fOnInfo(fg_Format("All ready to start stage '{}'", CAppManagerInterface::fs_UpdateStageToStr(_Stage)));
						o_Promise.f_SetResult();
						return true;
					}
					return false;
				}
				, fg_Format("Remote app manager failed before reaching '{}' stage", CAppManagerInterface::fs_UpdateStageToStr(_Stage))
				, fg_Format("Timed out waiting for other AppManagers to reach '{}' stage", CAppManagerInterface::fs_UpdateStageToStr(_Stage))
				, fg_Format("Timed out waiting for known hosts while waiting for other AppManagers to reach '{}' stage", CAppManagerInterface::fs_UpdateStageToStr(_Stage))
				, (_Flags & EWaitStageFlag_IgnoreFailed) != 0
			)
		;

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_Coordination_OneAtATime_WaitForOurTurnToUpdate(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		CRemoteApplicationWithTypeKey RemoteKey(*_pState->m_pApplication, _pState->m_bBypassCoordination);

		// First wait for all applications to be fully ready for doing update without being dependent on version manager
		co_await fp_Coordination_WaitForAllToReachWantUpdateStage(_pState, EUpdateStage::EUpdateStage_StopOldApp, 30.0 * 60.0, EWaitStageFlag_None, TCFunctionMutable<bool ()>{});

		_pState->m_fOnInfo("Waiting for our turn to update");

		co_await fp_Coordination_WaitForState
			(
				_pState
				, 60.0 * 60.0
				, [=, this](TCPromise<void> &o_Promise) -> bool
				{
					CStr SmallestHostID = mp_State.m_HostID;
					for (auto &RemoteAppManager : mp_RemoteAppManagerState)
					{
						bool bAllFinished = true;
						for (auto &AppInfo : RemoteAppManager.m_AppInfos)
						{
							if (!AppInfo.m_AppInfo.m_bAutoUpdate)
								continue;

							if (RemoteKey != CRemoteApplicationWithTypeKey(AppInfo.m_AppInfo, false))
								continue;

							if (fg_IsSameVersion(AppInfo.m_AppInfo.m_VersionID, AppInfo.m_AppInfo.m_VersionTime, _pState->m_VersionID, _pState->m_VersionTime))
								continue; // Already installed this version

							if (AppInfo.m_AppInfo.m_UpdateStage != EUpdateStage::EUpdateStage_Finished)
							{
								bAllFinished = false;
								break;
							}
						}
						if (bAllFinished)
							continue;
						SmallestHostID = fg_Min(SmallestHostID, mp_RemoteAppManagerState.fs_GetKey(RemoteAppManager));
					}

					if (SmallestHostID == mp_State.m_HostID)
					{
						CStr SmallestApplication;
						for (auto &pApplication : mp_Applications)
						{
							auto &Application = *pApplication;

							if (!Application.m_Settings.m_bAutoUpdate)
								continue;

							if (RemoteKey != CRemoteApplicationWithTypeKey(Application, _pState->m_bBypassCoordination && pApplication == _pState->m_pApplication))
								continue;

							if
							(
								fg_IsSameVersion
								(
									Application.m_LastInstalledVersionFinished
									, Application.m_LastInstalledVersionInfoFinished.m_Time
									, _pState->m_VersionID
									, _pState->m_VersionTime
								)
							)
							{
								continue; // Already installed this version
							}

							if (Application.m_UpdateStage == EUpdateStage::EUpdateStage_Finished)
								continue;

							if (SmallestApplication.f_IsEmpty() || Application.m_Name < SmallestApplication)
								SmallestApplication = Application.m_Name;
						}

						if (_pState->m_pApplication->m_Name == SmallestApplication)
						{
#if DDebugAppTurnUpdateLogic > 0
							DMibConOut("[{}, {a-,sj20}, {a-,sj8}] # Smallest updating\n", this, RemoteKey, _pState->m_pApplication->m_Name);
#endif
							_pState->m_fOnInfo("Our turn to update");
							o_Promise.f_SetResult();
							return true;
						}
						else
						{
#if DDebugAppTurnUpdateLogic > 1
							DMibConOut("[{}, {a-,sj20}, {a-,sj8}] # NOT Smallest {2} != {3}\n", this, RemoteKey, _pState->m_pApplication->m_Name, SmallestApplication);
#endif
						}
					}
					return false;
				}
				, "Remote app manager failed while waiting for our turn to update"
				, "Timed out waiting for our turn to update"
				, "Timed out waiting for known hosts while waiting for our turn to update"
				, false
			)
		;

		co_return {};
	}

	auto CAppManagerActor::fp_Coordination_WaitForState
		(
			TCSharedPointerSupportWeak<CUpdateApplicationState> _pState
			, fp64 _Timeout
			, TCFunctionMutable<bool (TCPromise<void> &_Promise)> _fEvalState
			, CStr _RemoteFailError
			, CStr _TimeoutError
			, CStr _KnownHostsTimeoutError
			, bool _bIgnoreFailed
		)
		-> TCFuture<void>
	{
		TCPromise<void> Promise;

		CRemoteApplicationWithTypeKey RemoteKey(*_pState->m_pApplication, _pState->m_bBypassCoordination);

		// The agent distributions of all platforms share the update group and source of the host's self-update, but each platform has builds of
		// its own, so a failure of another platform doesn't hold this one.
		CStr AgentPlatform = _pState->m_pApplication->f_AgentDistributionPlatform();

		TCSharedPointerSupportWeak<COnAppUpdateInfoChange> pOnAppUpdateInfoChange = fg_Construct();
		mp_OnAppUpdateInfoChange[pOnAppUpdateInfoChange];

		struct CState
		{
			CStopwatch m_DisconnectStopwatch;
			bool m_bWasDisconnected = false;
		};

		TCSharedPointer<CState> pState = fg_Construct();

		pOnAppUpdateInfoChange->m_fOnChanged = [=, this, pOnAppUpdateInfoChangeWeak = pOnAppUpdateInfoChange.f_Weak()]() mutable
			{
				auto pOnAppUpdateInfoChange = pOnAppUpdateInfoChangeWeak.f_Lock();
				if (!pOnAppUpdateInfoChange)
					return;

				if (_pState->f_CheckAbort(Promise))
				{
					mp_OnAppUpdateInfoChange.f_Remove(pOnAppUpdateInfoChangeWeak);
					return;
				}

				bool bFailed = false;

				TCSet<CStr> RemoteKnownHosts;
				auto *pRemoteKnownHosts = mp_KnownRemoteApplications.f_FindEqual(RemoteKey.f_WithoutType());
				if (pRemoteKnownHosts)
					RemoteKnownHosts = *pRemoteKnownHosts;

				// The known hosts of the group are the hosts that have run its application. They are waited for while they aren't connected, so
				// that an update never proceeds without a member, such as a replica of a database. A connected AppManager that isn't a known host
				// doesn't take part, also when it knows the group. Bypassing coordination changes the update order, not this: such an update still
				// waits for them. Applications without a version manager application have no known hosts.
				TCSet<CStr> WaitForHosts = RemoteKnownHosts;
				WaitForHosts.f_Remove(mp_State.m_HostID);

				for (auto &RemoteAppManager : mp_RemoteAppManagerState)
				{
					if (!RemoteAppManager.m_bInitialStateReceived)
						continue;

					// An AppManager sends its first application of the group before its known hosts of the group, so it is waited for until they
					// arrive. After a reconnect each side adds the known hosts the other advertises, so the lists converge after an exchange of
					// changes, which is waited for too. The failures it reports meanwhile still fail the update.
					auto &RemoteHostID = mp_RemoteAppManagerState.fs_GetKey(RemoteAppManager);
					auto *pKnownApplications = RemoteAppManager.m_KnownApplications.f_FindEqual(RemoteKey.f_WithoutType());
					if (pKnownApplications && *pKnownApplications == RemoteKnownHosts)
						WaitForHosts.f_Remove(RemoteHostID);

					for (auto &AppInfo : RemoteAppManager.m_AppInfos)
					{
						if (RemoteKey != CRemoteApplicationWithTypeKey(AppInfo.m_AppInfo, false))
							continue;

						if (!AgentPlatform.f_IsEmpty() && AppInfo.m_AppInfo.m_VersionID.m_Platform != AgentPlatform)
							continue;

						if (fg_IsSameVersion(AppInfo.m_AppInfo.m_VersionID, AppInfo.m_AppInfo.m_VersionTime, _pState->m_VersionID, _pState->m_VersionTime))
							continue; // Already installed this version

						if
						(
							fg_IsSameVersion(AppInfo.m_AppInfo.m_FailedVersionID, AppInfo.m_AppInfo.m_FailedVersionTime, _pState->m_VersionID, _pState->m_VersionTime)
							&& AppInfo.m_AppInfo.m_FailedVersionRetrySequence == _pState->m_VersionRetrySequence
							&& !_pState->m_bBypassCoordination
						)
						{
							bFailed = true;
							break;
						}

						if (AppInfo.m_AppInfo.m_WantUpdateStage == EUpdateStage::EUpdateStage_Failed && !_bIgnoreFailed)
						{
							bFailed = true;
							break;
						}
					}
				}

				// We might have several local applications with the same version manager application, so check locals as well
				for (auto &pApplication : mp_Applications)
				{
					auto &Application = *pApplication;
					if (RemoteKey != CRemoteApplicationWithTypeKey(Application, _pState->m_bBypassCoordination && pApplication == _pState->m_pApplication))
						continue;

					if (!AgentPlatform.f_IsEmpty() && Application.m_LastInstalledVersionFinished.m_Platform != AgentPlatform)
						continue;

					if (fg_IsSameVersion(Application.m_LastInstalledVersionFinished, Application.m_LastInstalledVersionInfoFinished.m_Time, _pState->m_VersionID, _pState->m_VersionTime))
						continue; // Already installed this version

					if
					(
						fg_IsSameVersion(Application.m_LastFailedInstalledVersion, Application.m_LastFailedInstalledVersionTime, _pState->m_VersionID, _pState->m_VersionTime)
						&& Application.m_LastFailedInstalledVersionRetrySequence == _pState->m_VersionRetrySequence
						&& !_pState->m_bBypassCoordination
					)
					{
						bFailed = true;
						break;
					}

					if (Application.m_WantUpdateStage == EUpdateStage::EUpdateStage_Failed && !_bIgnoreFailed)
					{
						bFailed = true;
						break;
					}
				}

				if (bFailed)
				{
					if (!Promise.f_IsSet())
						Promise.f_SetException(DErrorInstance(_RemoteFailError));
					mp_OnAppUpdateInfoChange.f_Remove(pOnAppUpdateInfoChangeWeak);
					return;
				}

				if (!WaitForHosts.f_IsEmpty())
				{
					if (!pState->m_bWasDisconnected)
					{
						pState->m_bWasDisconnected = true;
						pState->m_DisconnectStopwatch.f_Start();
					}
					return; // Wait for the known hosts to connect and agree
				}

				pState->m_bWasDisconnected = false;

				if (_fEvalState(Promise))
				{
					mp_OnAppUpdateInfoChange.f_Remove(pOnAppUpdateInfoChangeWeak);
					return;
				}
			}
		;

		fp64 DisconnectTimeout = 5.0 * 60.0;
		if (_Timeout <= DisconnectTimeout)
			DisconnectTimeout = _Timeout / 2.0;

		fg_RegisterTimer
			(
				1.0 * 60.0
				, [=, this, pOnAppUpdateInfoChangeWeak = pOnAppUpdateInfoChange.f_Weak()]() -> TCFuture<void>
				{
					if (pState->m_bWasDisconnected && pState->m_DisconnectStopwatch.f_GetTime() >= DisconnectTimeout)
					{
						if (!Promise.f_IsSet())
							Promise.f_SetException(DErrorInstance(_KnownHostsTimeoutError));
						mp_OnAppUpdateInfoChange.f_Remove(pOnAppUpdateInfoChangeWeak);
					}
					co_return {};
				}
			)
			> [pOnAppUpdateInfoChangeWeak = pOnAppUpdateInfoChange.f_Weak()](TCAsyncResult<CActorSubscription> &&_Subscription)
			{
				auto pOnAppUpdateInfoChange = pOnAppUpdateInfoChangeWeak.f_Lock();
				if (!pOnAppUpdateInfoChange)
					return;
				pOnAppUpdateInfoChange->m_DisconnectTimerSubscription = fg_Move(*_Subscription);
			}
		;

		fg_OneshotTimerAbortable
			(
				_Timeout
				, [=, this, pOnAppUpdateInfoChangeWeak = pOnAppUpdateInfoChange.f_Weak()]() -> TCFuture<void>
				{
					if (!Promise.f_IsSet())
						Promise.f_SetException(DErrorInstance(_TimeoutError));
					mp_OnAppUpdateInfoChange.f_Remove(pOnAppUpdateInfoChangeWeak);

					co_return {};
				}
			)
			> [pOnAppUpdateInfoChangeWeak = pOnAppUpdateInfoChange.f_Weak()](TCAsyncResult<CActorSubscription> &&_Subscription)
			{
				auto pOnAppUpdateInfoChange = pOnAppUpdateInfoChangeWeak.f_Lock();
				if (!pOnAppUpdateInfoChange)
					return;
				pOnAppUpdateInfoChange->m_TimerSubscription = fg_Move(*_Subscription);
			}
		;

		pOnAppUpdateInfoChange->m_fOnChanged();

		co_return co_await Promise.f_MoveFuture();
	}
}
