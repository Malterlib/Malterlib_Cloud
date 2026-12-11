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

		CVersionManager::CSubscribeToUpdates SubscriptionParams;
		SubscriptionParams.m_Application = CStr(); // All applications we have access to
		// The initial versions are the newest of each application across the subscribed platforms. Later versions of every platform arrive as
		// notifications.
		SubscriptionParams.m_nInitial = 20;
		SubscriptionParams.m_Platforms = mp_KnownPlatforms;
		SubscriptionParams.m_fOnNewVersions = g_ActorFunctor / [this, Actor = _VersionManager.f_Weak(), AllowDestroy = g_AllowWrongThreadDestroy]
			(CVersionManager::CNewVersionNotifications _NewVersions) -> NConcurrency::TCFuture<CVersionManager::CNewVersionNotifications::CResult>
			{
				auto *pManager = mp_VersionManagers.f_FindEqual(Actor);
				if (!pManager)
					co_return DMibErrorInstance("Manager gone");

				auto &Manager = *pManager;

				if (_NewVersions.m_bFullResend)
					Manager.m_Versions.f_Clear();

				for (auto &NewVersion : _NewVersions.m_NewVersions)
				{
					// Update selection orders versions by time. Version managers refuse uploads without a valid time, so a version without one
					// is a legacy upload, which a refresh doesn't turn an offered build into.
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

				// A full resend clears this manager's cached versions. Query agent distribution platforms again because the subscription can
				// omit them. Startup waits for the initial notification, so list in the background and check for updates when the listings
				// finish, but not before the delay that lets other managers send their versions. An agent distribution whose update source
				// changes is listed at the next full resend, and before that new versions reach it as notifications.
				TCSharedPointer<bool> pAutoUpdateDelayPassed;
				TCSharedPointer<bool> pListingsPending;
				if (_NewVersions.m_bFullResend)
				{
					pAutoUpdateDelayPassed = fg_Construct(false);
					auto VersionManager = Manager.f_GetManager();

					TCMap<CStr, TCSet<CStr>> AgentPlatforms;
					for (auto &pApplication : mp_Applications)
					{
						CStr Platform = pApplication->f_AgentDistributionPlatform();
						if (!Platform.f_IsEmpty() && !pApplication->m_Settings.m_VersionManagerApplication.f_IsEmpty())
							AgentPlatforms[pApplication->m_Settings.m_VersionManagerApplication][Platform];
					}

					TCFutureVector<void> ListResults;
					for (auto &Platforms : AgentPlatforms)
					{
						for (auto &Platform : Platforms)
							fp_VersionManagerListPlatformVersionsFrom(VersionManager, AgentPlatforms.fs_GetKey(Platforms), Platform) > ListResults;
					}

					// Automatic updates select a version once the listings are done too, so that they don't install a build that a listing still
					// to come supersedes. A manual update selects from the versions known when it runs. Only this resend's listings hold the
					// check: a check that an add of an agent distribution runs meanwhile can install an older build, and the check that ends these
					// listings then installs the newer one.
					if (!ListResults.f_IsEmpty())
					{
						pListingsPending = fg_Construct(true);
						fg_AllDone(ListResults) > [this, pAutoUpdateDelayPassed, pListingsPending](TCAsyncResult<void> &&_Result)
							{
								if (!_Result)
									DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to list the versions of agent platforms: {}", _Result.f_GetExceptionStr());

								*pListingsPending = false;

								// The check after the delay covers listings that finish before it.
								if (*pAutoUpdateDelayPassed)
									fp_AutoUpdate_Update();
							}
						;
					}
				}

				if (_NewVersions.m_bFullResend && mp_AutoUpdateDelay >= 0.01)
				{
					DMibLog(Debug, "Delaying after first version notification: {}", mp_AutoUpdateDelay);
					++mp_nAutoUpdateDelays;
					auto DelayScope = g_OnScopeExitActor / [this]
						{
							--mp_nAutoUpdateDelays;
						}
					;
					co_await fg_Timeout(mp_AutoUpdateDelay); // Wait for other managers to send their versions

					// The scope only ends a delay whose coroutine is destroyed. It queues the decrement, which the check below would still
					// see as a running delay.
					DelayScope->f_Clear();
					--mp_nAutoUpdateDelays;
				}

				if (pAutoUpdateDelayPassed)
					*pAutoUpdateDelayPassed = true;

				if (!pListingsPending || !*pListingsPending)
					fp_AutoUpdate_Update();

				co_return {};
			}
		;

		umint SubscribeSequence = ++pVersionManagerState->m_SubscribeSequence;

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

	// Lists versions for _Platform because a subscription that selects across all platforms can omit that platform.
	TCFuture<void> CAppManagerActor::fp_VersionManagerListPlatformVersions(CStr _Application, CStr _Platform)
	{
		TCVector<TCDistributedActor<CVersionManager>> Managers;
		for (auto &Manager : mp_VersionManagers)
			Managers.f_Insert(Manager.f_GetManager());

		for (auto &Manager : Managers)
			co_await fp_VersionManagerListPlatformVersionsFrom(Manager, _Application, _Platform);

		co_return {};
	}

	// Retry listing after failure until it succeeds or _Manager's subscription changes. A full resend can clear platform-specific results that
	// the subscription may omit.
	TCFuture<void> CAppManagerActor::fp_VersionManagerListPlatformVersionsFrom(TCDistributedActor<CVersionManager> _Manager, CStr _Application, CStr _Platform)
	{
		auto *pState = mp_VersionManagers.f_FindEqual(_Manager);
		if (!pState)
			co_return {};

		umint SubscribeSequence = pState->m_SubscribeSequence;

		auto Result = co_await fp_VersionManagerTryListPlatformVersionsFrom(_Manager, _Application, _Platform).f_Wrap();
		if (Result)
			co_return {};

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to list the versions of '{}' from a version manager: {}", _Application, Result.f_GetExceptionStr());

		pState = mp_VersionManagers.f_FindEqual(_Manager);
		if (!pState || pState->m_SubscribeSequence != SubscribeSequence)
			co_return {};

		// A full resend lists again while an earlier retry can still be waiting. Access denied can't be told apart from other failures, so a
		// denied listing is retried too.
		auto &RetrySequence = pState->m_ListRetrySequences[_Application][_Platform];
		if (RetrySequence == SubscribeSequence)
			co_return {};

		RetrySequence = SubscribeSequence;

		fp_VersionManagerRetryListPlatformVersions(_Manager, _Application, _Platform, SubscribeSequence)
			> fg_LogError("Malterlib/Cloud/AppManager", "Failed to list the versions of an agent platform again")
		;

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_VersionManagerRetryListPlatformVersions(TCDistributedActor<CVersionManager> _Manager, CStr _Application, CStr _Platform, umint _SubscribeSequence)
	{
		auto CheckDestroy = co_await f_CheckDestroyedOnResume();

		while (true)
		{
			co_await fg_Timeout(60.0);

			auto *pState = mp_VersionManagers.f_FindEqual(_Manager);
			if (!pState)
				co_return {};

			// Stop once no installed application uses the platform, as after the removal of an agent distribution or a failed add. An add that
			// still downloads doesn't count, so the retry can stop before it registers; builds of the platform then reach it as notifications or
			// with the next full resend.
			bool bPlatformUsed = false;
			for (auto &pApplication : mp_Applications)
			{
				if (pApplication->m_Settings.m_VersionManagerApplication == _Application && pApplication->m_LastInstalledVersion.m_Platform == _Platform)
				{
					bPlatformUsed = true;
					break;
				}
			}

			if (pState->m_SubscribeSequence != _SubscribeSequence || !bPlatformUsed)
			{
				fp_VersionManagerRemoveListRetry(*pState, _Application, _Platform, _SubscribeSequence);
				co_return {};
			}

			auto Result = co_await fp_VersionManagerTryListPlatformVersionsFrom(_Manager, _Application, _Platform).f_Wrap();
			if (Result)
			{
				if (auto *pListedState = mp_VersionManagers.f_FindEqual(_Manager))
					fp_VersionManagerRemoveListRetry(*pListedState, _Application, _Platform, _SubscribeSequence);
				break;
			}

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to list the versions of '{}' from a version manager again: {}", _Application, Result.f_GetExceptionStr());
		}

		fp_AutoUpdate_Update();

		co_return {};
	}

	void CAppManagerActor::fp_VersionManagerRemoveListRetry(CVersionManagerState &o_State, CStr const &_Application, CStr const &_Platform, umint _SubscribeSequence)
	{
		auto *pPlatforms = o_State.m_ListRetrySequences.f_FindEqual(_Application);
		if (!pPlatforms)
			return;

		auto *pSequence = pPlatforms->f_FindEqual(_Platform);
		if (!pSequence || *pSequence != _SubscribeSequence)
			return;

		pPlatforms->f_Remove(pSequence);
		if (pPlatforms->f_IsEmpty())
			o_State.m_ListRetrySequences.f_Remove(pPlatforms);
	}

	TCFuture<void> CAppManagerActor::fp_VersionManagerTryListPlatformVersionsFrom(TCDistributedActor<CVersionManager> _Manager, CStr _Application, CStr _Platform)
	{
		CVersionManager::CListVersions Params;
		Params.m_ForApplication = _Application;

		// The listing holds the whole version history of the application, as for the version listing of the cloud client, and must fit in one
		// reply.
		auto Result = co_await _Manager.f_CallActor(&CVersionManager::f_ListVersions)(fg_Move(Params)).f_Timeout(60.0, "Timed out listing the versions of the application");

		auto *pState = mp_VersionManagers.f_FindEqual(_Manager);
		if (!pState)
			co_return {};

		auto *pVersions = Result.m_Versions.f_FindEqual(_Application);
		if (!pVersions)
			co_return {};

		// Version managers don't notify removed versions, so like the versions from the subscription, a listing only adds them and removed ones
		// stay cached until the next subscription. A reply to a listing of an earlier subscription is added too: its builds were offered by the
		// same manager, and a withdrawn one among them stays cached as a withdrawn build does without a new subscription.
		for (auto &VersionInfo : *pVersions)
		{
			auto &VersionID = pVersions->fs_GetKey(VersionInfo);
			if (VersionID.m_Platform != _Platform)
				continue;

			// Update selection orders versions by time.
			if (!VersionInfo.m_Time.f_IsValid())
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Warning
						, "<{}> Skipping version {} of application '{}', which has no valid time"
						, pState->m_HostInfo.m_HostInfo
						, VersionID
						, _Application
					)
				;
				continue;
			}

			auto &Version = *(pState->m_Versions[_Application](VersionID, pState));
			Version.f_SetApplication(nullptr);
			auto &Application = *mp_VersionManagerApplications(_Application, *this);
			Version.m_VersionInfo = VersionInfo;
			Version.f_SetApplication(&Application);
		}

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

	// Shutdown doesn't wait for the version manager to reply, so the request ends when shutdown starts, and isn't sent once it started.
	auto CAppManagerActor::fp_StartVersionDownload(TCDistributedActor<CVersionManager> _Manager, CVersionManager::CStartDownloadVersion _StartDownload)
		-> TCFuture<CVersionManager::CStartDownloadVersion::CResult>
	{
		if (mp_bStoppingApp || mp_State.m_bStoppingApp)
			co_return DMibErrorInstance("Failed to start download on remote server: The AppManager is shutting down");

		uint64 iShutdownWait = 0;
		auto ShutdownWait = fp_WaitForShutdownStart(iShutdownWait);
		auto EndShutdownWait = g_OnScopeExit / [this, iShutdownWait]
			{
				fp_EndShutdownStartWait(iShutdownWait);
			}
		;

		auto [Result, ShutdownResult] = co_await
			(
				fg_AnyDone
				(
					_Manager.f_CallActor(&CVersionManager::f_DownloadVersion)(fg_Move(_StartDownload)).f_Timeout(60.0, "Timed out waiting for version manager to reply")
					, fg_Move(ShutdownWait)
				)
				% "Failed to start download on remote server"
			)
		;

		if (!Result)
			co_return DMibErrorInstance("Failed to start download on remote server: The AppManager is shutting down");

		co_return fg_Move(*Result);
	}

	auto CAppManagerActor::fp_DownloadApplicationFromManager
		(
			TCDistributedActor<CVersionManager> _Manager
			, CStr _ApplicationName
			, CVersionManager::CVersionIDAndPlatform _VersionID
			, CStr _DestinationDir
		)
		-> TCFuture<CVersionManager::CVersionInformation>
	{
		using namespace NStr;

		// Shutdown ends the downloads in mp_Downloads, so none may start after it.
		if (mp_bStoppingApp || mp_State.m_bStoppingApp)
			co_return DMibErrorInstance("AppManager stopped");

		auto const DownloadID = fg_RandomID(mp_Downloads);
		auto &DownloadState = mp_Downloads[DownloadID];

		// The download ends once the receive actor is destroyed, which waits for the write that the transfer runs and closes the files it wrote,
		// also with the deprecated transfer of a version manager before 0x109, so no write of the transfer reaches the destination and no file
		// stays open after the download returned: the caller can release the storage it downloads into. A destroy that returns at
		// once because the abort of the version manager destroys the receive also finds the writes ended, since that abort ends them first.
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
				(void)co_await fg_Exchange(DownloadState.m_Subscription, nullptr)->f_Destroy().f_Wrap();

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
				(void)co_await fg_Exchange(DownloadState.m_Subscription, nullptr)->f_Destroy().f_Wrap();

			if (!ReceiveResult)
				co_return ReceiveResult.f_GetException();

			co_return fg_Move(Result.m_VersionInfo);
		}
	}

	TCFuture<CVersionManager::CVersionInformation> CAppManagerActor::fp_DownloadApplication(CStr _ApplicationName, CVersionManager::CVersionIDAndPlatform _VersionID, CStr _DestinationDir)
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
		pState->m_fContinue = [this, Promise = fg_Move(Promise.m_Promise), _ApplicationName, _VersionID, _DestinationDir](TCSharedPointer<CState> const &_pState)
			{
				if (_pState->m_ManagersToTry.f_IsEmpty())
				{
					Promise.f_SetException(DMibErrorInstance(fg_Format("Failed to download the application from any manager: {}", _pState->m_Errors)));
					return;
				}
				auto Manager = _pState->m_ManagersToTry.f_Pop();
				fp_DownloadApplicationFromManager(Manager, _ApplicationName, _VersionID, _DestinationDir) > [_pState, Promise](TCAsyncResult<CVersionManager::CVersionInformation> &&_Result)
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

		// Update selection orders versions by time. Version managers refuse uploads without a valid time, so only a legacy upload has none, and
		// the version managers that offer one build have the same copy of it.
		if (!VersionInfo.m_Time.f_IsValid())
			co_return DMibErrorInstance("Version '{}' of application '{}' has no valid time"_f << _VersionID << _ApplicationName);

		co_return fg_Move(VersionInfo);
	}
}
