// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>
#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	using namespace NMib::NStr;

	CAppManagerActor::CVersionManagerVersion::CVersionManagerVersion(CVersionManagerState *_pVersionManager)
		: m_pVersionManager(_pVersionManager)
	{
	}

	CAppManagerActor::CVersionManagerVersion::~CVersionManagerVersion()
	{
		f_SetApplication(nullptr);
	}

	void CAppManagerActor::CVersionManagerVersion::f_SetApplication(CVersionManagerApplication *_pApplication)
	{
		if (m_pApplication)
		{
			m_pApplication->m_VersionsByTime.f_Remove(*this);
			m_pApplication->m_Versions.f_Remove(*this);
			if (m_pApplication->m_VersionsByTime.f_IsEmpty() && m_pApplication->m_Versions.f_IsEmpty())
				m_pApplication->m_This.mp_VersionManagerApplications.f_Remove(m_pApplication);
			m_pApplication = nullptr;
		}
		if (!_pApplication)
			return;
		_pApplication->m_VersionsByTime.f_Insert(*this);
		_pApplication->m_Versions.f_Insert(*this);
		m_pApplication = _pApplication;
	}

	CVersionManager::CVersionIDAndPlatform const &CAppManagerActor::CVersionManagerVersion::f_GetVersionID() const
	{
		return TCMap<CVersionManager::CVersionIDAndPlatform, CVersionManagerVersion>::fs_GetKey(*this);
	}

	COrdering_Partial CAppManagerActor::CVersionManagerVersion::CCompareApplicationByTime::operator () (CVersionManagerVersion const &_Left, CVersionManagerVersion const &_Right) const
	{
		auto *pLeft = &_Left;
		auto *pRight = &_Right;

		return NStorage::fg_TupleReferences(_Left.m_VersionInfo.m_Time, _Left.f_GetVersionID(), pLeft)
			<=> NStorage::fg_TupleReferences(_Right.m_VersionInfo.m_Time, _Right.f_GetVersionID(), pRight)
		;
	}

	COrdering_Partial CAppManagerActor::CVersionManagerVersion::CCompareApplication::operator () (CVersionManagerVersion const &_Left, CVersionManagerVersion const &_Right) const
	{
		auto *pLeft = &_Left;
		auto *pRight = &_Right;

		return NStorage::fg_TupleReferences(_Left.f_GetVersionID(), pLeft) <=> NStorage::fg_TupleReferences(_Right.f_GetVersionID(), pRight);
	}

	auto CAppManagerActor::CVersionManagerVersion::CCompareApplication::operator () (CVersionManager::CVersionIDAndPlatform const &_Left, CVersionManagerVersion const &_Right) const
		-> COrdering_Partial
	{
		return _Left <=> _Right.f_GetVersionID();
	}

	auto CAppManagerActor::CVersionManagerVersion::CCompareApplication::operator () (CVersionManagerVersion const &_Left, CVersionManager::CVersionIDAndPlatform const &_Right) const
		-> COrdering_Partial
	{
		return _Left.f_GetVersionID() <=> _Right;
	}

	CAppManagerActor::CVersionManagerApplication::CVersionManagerApplication(CAppManagerActor &_This)
		: m_This(_This)
	{
	}

	TCFuture<void> CAppManagerActor::fp_VersionManagerSubscribe(TCDistributedActor<CVersionManager> _VersionManager)
	{
		auto *pVersionManagerState = mp_VersionManagers.f_FindEqual(_VersionManager);
		if (!pVersionManagerState)
			co_return {};

		pVersionManagerState->m_Subscription.f_Clear();

		umint SubscribeSequence = ++pVersionManagerState->m_SubscribeSequence;

		CVersionManager::CSubscribeToUpdates SubscriptionParams;
		SubscriptionParams.m_Application = CStr(); // All applications we have access to
		SubscriptionParams.m_nInitial = 20;
		SubscriptionParams.m_Platforms = mp_KnownPlatforms;
		SubscriptionParams.m_fOnNewVersions = g_ActorFunctor / [this, Actor = _VersionManager.f_Weak(), SubscribeSequence, AllowDestroy = g_AllowWrongThreadDestroy]
			(CVersionManager::CNewVersionNotifications _NewVersions) -> NConcurrency::TCFuture<CVersionManager::CNewVersionNotifications::CResult>
			{
				auto *pManager = mp_VersionManagers.f_FindEqual(Actor);
				if (!pManager)
					co_return DMibErrorInstance("Manager gone");

				auto &Manager = *pManager;

				// Ignore a replaced subscription's notifications. An older full resend could clear versions for newly added platforms.
				if (SubscribeSequence != Manager.m_SubscribeSequence)
					co_return {};

				if (_NewVersions.m_bFullResend)
					Manager.m_Versions.f_Clear();

				for (auto &NewVersion : _NewVersions.m_NewVersions)
				{
					if (!NewVersion.m_VersionInfo.m_Time.f_IsValid())
					{
						DMibLogWithCategory
							(
								Malterlib/Cloud/AppManager
								, Warning
								, "<{}> Skipping version {} of application '{}', which has no valid time"
								, Manager.m_HostInfo.m_HostInfo
								, NewVersion.m_VersionIDAndPlatform
								, NewVersion.m_Application
							)
						;
						continue;
					}

					auto &Version = *(Manager.m_Versions[NewVersion.m_Application](NewVersion.m_VersionIDAndPlatform, &Manager));
					Version.f_SetApplication(nullptr);
					auto &Application = *mp_VersionManagerApplications(NewVersion.m_Application, *this);
					Version.m_VersionInfo = fg_Move(NewVersion.m_VersionInfo);
					Version.f_SetApplication(&Application);
				}

				if (_NewVersions.m_bFullResend && mp_AutoUpdateDelay >= 0.01)
				{
					DMibLog(Debug, "Delaying after first version notification: {}", mp_AutoUpdateDelay);
					co_await fg_Timeout(mp_AutoUpdateDelay); // Wait for other managers to send their versions
				}

				fp_AutoUpdate_Update();

				co_return {};
			}
		;

		auto Actor = _VersionManager.f_Weak();
		auto Subscription = co_await _VersionManager.f_CallActor(&CVersionManager::f_SubscribeToUpdates)(fg_Move(SubscriptionParams)).f_Wrap();
		auto *pManager = mp_VersionManagers.f_FindEqual(Actor);
		if (!Subscription)
		{
			CStr ErrorMessage = fg_Format("Error subscribing to version updates: {}", Subscription.f_GetExceptionStr());
			if (pManager)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "<{}> {}", pManager->m_HostInfo.m_HostInfo, ErrorMessage);
				mp_VersionManagers.f_Remove(pManager);
			}
			else
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "{}", ErrorMessage);
			co_return {};
		}

		if (!pManager)
			co_return {};

		if (SubscribeSequence != pManager->m_SubscribeSequence)
			co_return{};

		auto &Manager = *pManager;
		Manager.m_Subscription = fg_Move(Subscription->m_Subscription);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_VersionManagerResubscribeAll()
	{
		TCFutureVector<void> Results;
		for (auto &Manager : mp_VersionManagers)
			fp_VersionManagerSubscribe(Manager.f_GetManager()) > Results;

		co_await fg_AllDone(Results);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_VersionManagerSubscribePlatforms(TCSet<CStr> _Platforms)
	{
		bool bSubscribed = true;
		for (auto &Platform : _Platforms)
			bSubscribed = bSubscribed && mp_KnownPlatforms.f_FindEqual(Platform) && !mp_SubscribingPlatforms.f_FindEqual(Platform);

		if (bSubscribed)
			co_return {};

		// Wait for the current subscription refresh to finish or time out before starting another. Replacing it discards notifications
		// that the earlier caller could still be waiting for.
		auto Turn = co_await mp_SubscribePlatformsSequencer.f_Sequence();

		TCSet<CStr> NewPlatforms;
		for (auto &Platform : _Platforms)
		{
			if (mp_KnownPlatforms(Platform).f_WasCreated())
				NewPlatforms[Platform];
		}

		if (NewPlatforms.f_IsEmpty())
			co_return {};

		mp_SubscribingPlatforms = NewPlatforms;
		auto SubscribingScope = g_OnScopeExit / [this]
			{
				mp_SubscribingPlatforms.f_Clear();
			}
		;

		co_await fp_VersionManagerResubscribeAll().f_Timeout(60.0, "Timed out refreshing version subscriptions for new platforms").f_Wrap()
			> fg_LogWarning("Malterlib/Cloud/AppManager", "Could not finish refreshing version subscriptions for new platforms")
		;

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_VersionManagerAdded(TCDistributedActor<CVersionManager> _VersionManager, CTrustedActorInfo _Info)
	{
		auto &NewManager = mp_VersionManagers[_VersionManager];
		NewManager.m_HostInfo = _Info;
		co_await fp_VersionManagerSubscribe(_VersionManager);

		co_return {};
	}

	void CAppManagerActor::fp_VersionManagerRemoved(TCWeakDistributedActor<CActor> const &_VersionManager)
	{
		mp_VersionManagers.f_Remove(_VersionManager);
	}

	auto CAppManagerActor::fp_StartVersionDownload(TCDistributedActor<CVersionManager> _Manager, CVersionManager::CStartDownloadVersion _StartDownload)
		-> TCFuture<CVersionManager::CStartDownloadVersion::CResult>
	{
		if (mp_State.m_bStoppingApp)
			co_return DMibErrorInstance("Failed to start download on remote server: The AppManager is shutting down");

		co_return co_await
			(
				mp_Shutdown.f_EndAtShutdown
				(
					_Manager.f_CallActor(&CVersionManager::f_DownloadVersion)(fg_Move(_StartDownload)).f_Timeout(60.0, "Timed out waiting for version manager to reply")
				)
				% "Failed to start download on remote server"
			)
		;
	}

	auto CAppManagerActor::fp_DownloadApplicationFromManager
		(
			TCDistributedActor<CVersionManager> _Manager
			, CStr _ApplicationName
			, CVersionManager::CVersionIDAndPlatform _VersionID
			, CStr _DestinationDir
			, TCSharedPointer<CApplication> _pApplication
		)
		-> TCFuture<CVersionManager::CVersionInformation>
	{
		using namespace NStr;

		// Refuse new downloads once shutdown starts, since its cancellation pass only visits existing receivers.
		if (mp_State.m_bStoppingApp)
			co_return DMibErrorInstance("AppManager stopped");

		// A forced removal closes the storage that the download writes to
		auto fCheckRemoved = [this, _pApplication]() -> CExceptionPointer
			{
				if (_pApplication && (_pApplication->f_IsRemoving() || fp_UpdateLostParent(*_pApplication)))
					return DMibErrorInstance("The application is being removed");

				return nullptr;
			}
		;

		if (auto pException = fCheckRemoved())
			co_return pException;

		auto const DownloadID = fg_RandomID(mp_Downloads);
		auto &DownloadState = mp_Downloads[DownloadID];
		DownloadState.m_pApplication = _pApplication;

		// Await receiver teardown so it cancels queued writes, waits for running jobs and closes files for either transfer protocol.
		// In the generator protocol, a remote abort drains writes before starting receiver destruction because a second destroy request can return immediately.
		auto EndDownload = co_await fg_AsyncDestroyLogError
			(
				[this, DownloadID]() -> TCFuture<void>
				{
					auto *pDownload = mp_Downloads.f_FindEqual(DownloadID);
					if (!pDownload)
						return g_Void;

					TCFuture<void> ReceiveDestroyed;
					if (pDownload->m_ReceiveDestroy)
						ReceiveDestroyed = fg_Move(*pDownload->m_ReceiveDestroy);
					else
						ReceiveDestroyed = fg_Move(pDownload->m_DownloadVersionReceive).f_Destroy();

					mp_Downloads.f_Remove(DownloadID);

					return ReceiveDestroyed;
				}
			)
		;

		DownloadState.m_DownloadVersionReceive = fg_ConstructActor<CFileTransferReceive>
			(
				_DestinationDir
				, EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UnixAttributesValid
				, EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UnixAttributesValid
			)
		;

		if (_Manager->f_InterfaceVersion() >= CVersionManager::EProtocolVersion_AsyncGeneratorFileTransfer)
		{
			CVersionManager::CStartDownloadVersion StartDownload;
			StartDownload.m_Application = _ApplicationName;
			StartDownload.m_VersionIDAndPlatform = _VersionID;
			StartDownload.m_Subscription = co_await DownloadState.m_DownloadVersionReceive.f_Bind<&CFileTransferReceive::f_GetAbortSubscription>();

			auto Result = co_await fp_StartVersionDownload(_Manager, fg_Move(StartDownload));

			if (auto pException = fCheckRemoved())
				co_return pException;

			if (!Result.m_FilesGenerator)
				co_return DMibErrorInstance("Internal error: invalid files generator");

			DownloadState.m_Subscription = fg_Move(Result.m_Subscription);

			auto ReceiveResult = co_await
				(
					DownloadState.m_DownloadVersionReceive
					(
						&CFileTransferReceive::f_ReceiveFiles
						, CFileTransferSendDownloadFile::fs_TranslateGenerator<CFileTransferSendDownloadFile>(fg_Move(*Result.m_FilesGenerator))
						, NFile::gc_IdealNetworkQueueSize
						, CFileTransferReceive::EReceiveFlag_DeleteExisting
					)
					% "Failed to receive files"
				)
				.f_Wrap()
			;

			if (DownloadState.m_Subscription)
			{
				co_await mp_Shutdown.f_EndAtShutdown(fg_Exchange(DownloadState.m_Subscription, nullptr)->f_Destroy()).f_Wrap()
					> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end the download on the version manager")
				;
			}

			if (!ReceiveResult)
				co_return ReceiveResult.f_GetException();

			co_return fg_Move(Result.m_VersionInfo);
		}
		else
		{
			auto TransferContext = co_await
				(
					DownloadState.m_DownloadVersionReceive
					(
						&CFileTransferReceive::f_ReceiveFilesDeprecated
						, NFile::gc_IdealNetworkQueueSize
						, CFileTransferReceive::EReceiveFlag_DeleteExisting
					)
					% "Failed to initialize file transfer context"
				)
			;

			CVersionManager::CStartDownloadVersion StartDownload;
			StartDownload.m_Application = _ApplicationName;
			StartDownload.m_VersionIDAndPlatform = _VersionID;
			StartDownload.m_TransferContextDeprecated = fg_Move(TransferContext);

			if (_Manager->f_InterfaceVersion() >= CVersionManager::EProtocolVersion_RefactorToActorFunctorsUploadDownload)
				StartDownload.m_Subscription = co_await DownloadState.m_DownloadVersionReceive.f_Bind<&CFileTransferReceive::f_GetAbortSubscription>();

			auto Result = co_await fp_StartVersionDownload(_Manager, fg_Move(StartDownload));

			DownloadState.m_Subscription = fg_Move(Result.m_Subscription);

			auto ReceiveResult = co_await DownloadState.m_DownloadVersionReceive(&CFileTransferReceive::f_GetResultDeprecated).f_Wrap();

			if (DownloadState.m_Subscription)
			{
				co_await mp_Shutdown.f_EndAtShutdown(fg_Exchange(DownloadState.m_Subscription, nullptr)->f_Destroy()).f_Wrap()
					> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end the download on the version manager")
				;
			}

			if (!ReceiveResult)
				co_return ReceiveResult.f_GetException();

			co_return fg_Move(Result.m_VersionInfo);
		}
	}

	// Ends the downloads, transfers and processes in updates of the applications that a forced removal removes, since they would keep using the storage
	TCFuture<void> CAppManagerActor::fp_AbortWorkOfRemovedApplications(TCVector<TCSharedPointer<CApplication>> _Stopped)
	{
		for (auto &Download : mp_Downloads)
		{
			if (!Download.m_pApplication || !Download.m_pApplication->f_IsRemoving() || Download.m_ReceiveDestroy || !Download.m_DownloadVersionReceive)
				continue;

			TCActor<CFileTransferReceive> Receive = Download.m_DownloadVersionReceive;
			Download.m_ReceiveDestroy = fg_Move(Receive).f_Destroy();
		}

		TCFutureVector<void> ProcessEnds;
		for (auto &pUpdateWeak : mp_RunningUpdates)
		{
			auto pUpdate = pUpdateWeak.f_Lock();
			if (!pUpdate || !pUpdate->m_pApplication->f_IsRemoving())
				continue;

			pUpdate->f_AbortStageTransfer();

			// The new version must not start on data that is not migrated when the parent is added again or the AppManager restarts
			if (pUpdate->m_bMigrationPending && !pUpdate->m_pApplication->m_bDeleted)
			{
				pUpdate->m_pApplication->m_bPreventLaunch_Update = true;
				fp_UpdateApplicationJson(pUpdate->m_pApplication) > ProcessEnds;
			}
		}

		TCVector<TCFunctionMovable<TCFuture<void> ()>> Aborts;
		for (auto &Process : mp_RunningUpdateProcesses)
		{
			bool bWaitsForStopped = Process.m_bPostLaunch && _Stopped.f_Contains(Process.m_pApplication) >= 0;
			if (Process.m_fAbort && (Process.m_pApplication->f_IsRemoving() || bWaitsForStopped))
				Aborts.f_Insert(fg_Move(Process.m_fAbort));
		}

		for (auto &fAbort : Aborts)
			fAbort() > ProcessEnds;

		co_await fg_AllDone(ProcessEnds).f_Timeout(10.0, "Timed out ending the update processes of a removed application").f_Wrap()
			> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end the update processes of a removed application")
		;

		co_return {};
	}

	auto CAppManagerActor::fp_DownloadApplication(CStr _ApplicationName, CVersionManager::CVersionIDAndPlatform _VersionID, CStr _DestinationDir, TCSharedPointer<CApplication> _pApplication)
		-> TCFuture<CVersionManager::CVersionInformation>
	{
		TCSet<TCDistributedActor<CVersionManager>> ManagersToTrySet;
		struct CState
		{
			TCLinkedList<TCDistributedActor<CVersionManager>> m_ManagersToTry;
			TCFunctionMovable<void (TCSharedPointer<CState> const &_pState)> m_fContinue;
			CStr m_Errors;
		};

		TCSharedPointer<CState> pState = fg_Construct();

		auto fAddManager = [&](TCDistributedActor<CVersionManager> const &_Manager)
			{
				if (!ManagersToTrySet(_Manager).f_WasCreated())
					return;
				pState->m_ManagersToTry.f_Insert(_Manager);
			}
		;
		auto *pApplication = mp_VersionManagerApplications.f_FindEqual(_ApplicationName);
		if (pApplication)
		{
			auto *pVersion = pApplication->m_Versions.f_FindEqual(_VersionID);
			if (pVersion)
				fAddManager(pVersion->m_pVersionManager->f_GetManager());
			for (auto &Version : pApplication->m_Versions)
				fAddManager(Version.m_pVersionManager->f_GetManager());
			if (ManagersToTrySet.f_IsEmpty())
				co_return DMibErrorInstance("Found no version managers with this application on");
		}
		else
		{
			for (auto &VersionManager : mp_VersionManagers)
				fAddManager(VersionManager.f_GetManager());
			if (ManagersToTrySet.f_IsEmpty())
				co_return DMibErrorInstance("Found no version managers to check if application exists on");
		}

		TCPromiseFuturePair<CVersionManager::CVersionInformation> Promise;
		TCSharedPointer<CApplication> pInitialParent;
		if (_pApplication && _pApplication->m_pParentApplication)
			pInitialParent = fg_Explicit(_pApplication->m_pParentApplication);

		auto fIsRemoved = [_pApplication, pInitialParent]
			{
				return _pApplication && (_pApplication->f_IsRemoving() || _pApplication->m_pParentApplication != pInitialParent.f_Get());
			}
		;

		pState->m_fContinue = [this, Promise = fg_Move(Promise.m_Promise), _ApplicationName, _VersionID, _DestinationDir, _pApplication, fIsRemoved](TCSharedPointer<CState> const &_pState)
			{
				if (fIsRemoved())
				{
					Promise.f_SetException(DMibErrorInstance("Application '{}' or its parent was removed"_f << _pApplication->m_Name));
					return;
				}

				if (_pState->m_ManagersToTry.f_IsEmpty())
				{
					Promise.f_SetException(DMibErrorInstance(fg_Format("Failed to download the application from any manager: {}", _pState->m_Errors)));
					return;
				}
				auto Manager = _pState->m_ManagersToTry.f_Pop();
				fp_DownloadApplicationFromManager(Manager, _ApplicationName, _VersionID, _DestinationDir, _pApplication) > [_pState, Promise]
					(TCAsyncResult<CVersionManager::CVersionInformation> &&_Result)
					{
						if (!_Result)
						{
							fg_AddStrSep(_pState->m_Errors, _Result.f_GetExceptionStr(), "\n");
							_pState->m_fContinue(_pState);
							return;
						}
						Promise.f_SetResult(fg_Move(*_Result));
					}
				;
			}
		;

		pState->m_fContinue(pState);

		auto VersionInfo = co_await fg_Move(Promise.m_Future);

		if (fIsRemoved())
			co_return DMibErrorInstance("Application '{}' or its parent was removed"_f << _pApplication->m_Name);

		// Check the download metadata too. A VersionManager can still serve an old version that predates timestamp validation.
		if (!VersionInfo.m_Time.f_IsValid())
			co_return DMibErrorInstance("Cannot use version '{}' of application '{}' without a valid timestamp"_f << _VersionID << _ApplicationName);

#ifndef DPlatformFamily_Windows
		// Downloads create files readable only by the owner. For packages uploaded as directory trees, restore default modes before
		// installing from the download.
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					g_Dispatch(BlockingActorCheckout)
					/ [_DestinationDir, pAbort = mp_pAbortFileReplacements]
					{
						if (!fsp_FindPackageArchive(_DestinationDir).f_IsEmpty())
							return;

						constexpr EFileAttrib c_FileMode = EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_GroupRead | EFileAttrib_EveryoneRead;
						constexpr EFileAttrib c_DirectoryMode = c_FileMode | EFileAttrib_UserExecute | EFileAttrib_GroupExecute | EFileAttrib_EveryoneExecute;

						auto fCheckAbort = [&]
							{
								if (pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
									DMibError("AppManager cancelled the download during shutdown");
							}
						;

						CFile::CFindFilesOptions Options(_DestinationDir + "/*", true);
						Options.m_AttribMask = EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link;
						Options.m_fCheckAbort = fCheckAbort;

						for (auto &Found : CFile::fs_FindFiles(Options))
						{
							fCheckAbort();

							if (!(Found.m_Attribs & EFileAttrib_Link))
								CFile::fs_SetAttributes(Found.m_Path, (Found.m_Attribs & EFileAttrib_Directory) ? c_DirectoryMode : c_FileMode);
						}
					}
					% "Failed to set the modes of the downloaded files"
				)
			;
		}
#endif

		co_return fg_Move(VersionInfo);
	}
}
