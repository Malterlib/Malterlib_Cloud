// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Test_Malterlib_Cloud_AppManager.h"
#include <Mib/Cloud/App/TestApp>

#ifdef DPlatformFamily_Windows
#	include "Windows.h"
#endif

namespace NMib::NCloud::NCloudManager
{
	extern uint64 g_MaxDatabaseSize;
}

namespace
{
	struct CInitReconnectDelay
	{
		CInitReconnectDelay();
	};

	CInitReconnectDelay::CInitReconnectDelay()
	{
		// Override reconnect delay for whole process
		CDistributedAppActor_Settings::fs_GetGlobalDefaultSettings().m_ReconnectDelay = 1_ms;
	}

	assure_used CInitReconnectDelay g_InitReconnectDelay;
}

namespace NMib::NCloud
{
	namespace
	{
		// Packaging the test application takes over a second of CPU, so the suites of a test deployment share one package of the same files, which
		// the identity, size and write time of each file tell apart without reading the files.
		// Suites run in processes of their own at the same time. Each links the package it uses to _DestinationFile, so the suite that publishes
		// the package of a new deployment can delete the packages of earlier ones while other suites still use them. A suite that misses the
		// package writes it to a temporary file and publishes it only when no other suite did, so the package of a deployment doesn't change once
		// published. A suite stopped while it packages leaves its temporary file, which the next run of the suite doesn't reuse. The package
		// info is read from the deployed files afterwards, so a deployment that lands during the setup of a suite, which isn't a normal path,
		// can give it the info of the newer files. One account runs the tests of a deployment, so suites can write the cache that others created.
		TCFuture<CVersionManagerHelper::CPackageInfo> fg_CreateTestAppPackage(CVersionManagerHelper _VersionManagerHelper, CStr _SourceDirectory, CStr _DestinationFile)
		{
			CStr CacheDirectory = CFile::fs_GetPath(_SourceDirectory) / ".PackageCache";

			auto BlockingActorCheckout = fg_BlockingActor();

			auto [CacheFile, bLinked] = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [_SourceDirectory, CacheDirectory, _DestinationFile]() -> TCTuple<CStr, bool>
					{
						// The archive also holds the directories and the type and permissions of each entry. A deployment writes a changed file to a
						// new file that replaces it, also when it keeps the size and write time, so the identity of the file changes with its contents
						// without reading them.
						CFile::CFindFilesOptions FindOptions{_SourceDirectory + "/*", true};
						FindOptions.m_AttribMask = EFileAttrib_File | EFileAttrib_Directory;

						TCMap<CStr, CStr> Files;
						for (auto &File : CFile::fs_FindFiles(FindOptions))
						{
							CStr Entry = "{}"_f << uint64(CFile::fs_GetAttributesOnLink(File.m_Path));
							if (File.m_Attribs & EFileAttrib_File)
							{
								auto Identifier = CFile::fs_GetUniqueIdentifierOnLink(File.m_Path);
								Entry
									+= " {} {} {} {} {}"_f
									<< CFile::fs_GetFileSize(File.m_Path)
									<< NTime::CTimeConvert(CFile::fs_GetWriteTime(File.m_Path)).f_UnixMilliseconds()
									<< Identifier.m_VolumeID
									<< uint64(Identifier.m_FileID >> 64)
									<< uint64(Identifier.m_FileID)
								;
							}
							Files[File.m_Path] = Entry;
						}

						CStr Fingerprint;
						for (auto &File : Files)
							Fingerprint += "{} {}\n"_f << Files.fs_GetKey(File) << File;

						CStr CacheFile = CacheDirectory / (NCryptography::CHash_SHA256::fs_DigestFromData(Fingerprint.f_GetStr(), Fingerprint.f_GetLen()).f_GetString() + ".tar.zst");

						CFile::fs_CreateDirectory(CacheDirectory);

						// A missing package, also one that a suite publishing a newer deployment deleted, is packaged again
						try
						{
							CFile::fs_CreateHardLink(CacheFile, _DestinationFile);
							return {CacheFile, true};
						}
						catch (NFile::CExceptionFile const &)
						{
							return {CacheFile, false};
						}
					}
				)
			;

			if (!bLinked)
			{
				CStr TempFile = CacheDirectory / ("Temp{}.tar.zst"_f << NCryptography::fg_FastRandomID());
				auto PackageResult = co_await _VersionManagerHelper.f_CreatePackage(_SourceDirectory, TempFile, 4).f_Wrap();

				co_await
					(
						g_Dispatch(BlockingActorCheckout) / [TempFile, CacheFile, CacheDirectory, _DestinationFile, bPackaged = !!PackageResult]
						{
							auto RemoveTempFile = g_OnScopeExit / [TempFile]
								{
									try
									{
										if (CFile::fs_FileExists(TempFile))
											CFile::fs_DeleteFile(TempFile);
									}
									catch (NFile::CExceptionFile const &_Exception)
									{
										DMibLogWithCategory(Test, Info, "Failed to delete temporary package: {}", _Exception.f_GetErrorStr());
									}
								}
							;

							if (!bPackaged)
								return;

							// The package of another suite that published first stays, since suites can be using it
							try
							{
								CFile::fs_CreateHardLink(TempFile, CacheFile);
							}
							catch (NFile::CExceptionFile const &_Exception)
							{
								DMibLogWithCategory(Test, Info, "Not publishing the package, which another suite published: {}", _Exception.f_GetErrorStr());
							}

							// Suites that missed the package at the same time share the published one instead of each keeping its own. A suite that
							// publishes a newer deployment can have deleted it already.
							try
							{
								CFile::fs_CreateHardLink(CacheFile, _DestinationFile);
							}
							catch (NFile::CExceptionFile const &_Exception)
							{
								DMibLogWithCategory(Test, Info, "Using the own package, since the published package is gone: {}", _Exception.f_GetErrorStr());
								CFile::fs_CreateHardLink(TempFile, _DestinationFile);
							}

							// Packages of earlier deployments are no longer used. Temporary files belong to suites that are still packaging.
							for (auto &File : CFile::fs_FindFiles(CacheDirectory / "*.tar.zst", EFileAttrib_File, false))
							{
								if (File == CacheFile || CFile::fs_GetFile(File).f_StartsWith("Temp"))
									continue;

								try
								{
									CFile::fs_DeleteFile(File);
								}
								catch (NFile::CExceptionFile const &_Exception)
								{
									DMibLogWithCategory(Test, Info, "Failed to delete package of an earlier build: {}", _Exception.f_GetErrorStr());
								}
							}
						}
					)
				;

				if (!PackageResult)
					co_return PackageResult.f_GetException();
			}

			co_return co_await
				(
					g_Dispatch(BlockingActorCheckout) / [_SourceDirectory]
					{
						return CVersionManagerHelper::fs_GetSourcePackageInfo(_SourceDirectory);
					}
				)
			;
		}
	}

	void CTestStateChanges::f_Changed()
	{
		++m_Generation;

		auto ToWake = fg_Move(m_Waiting);
		for (auto &Promise : ToWake)
			Promise.f_SetResult();
	}

	// Resolves at once when the state changed after the wait read _Generation, and with false when it doesn't change within _Timeout or
	// _Timeout has passed, so a caller that checks again after each change stays within its deadline.
	TCFuture<bool> CTestStateChanges::f_WaitForChange(umint _Generation, fp64 _Timeout)
	{
		// Timers need at least a millisecond
		if (_Timeout < 0.001)
			co_return false;

		if (m_Generation != _Generation)
			co_return true;

		auto Future = m_Waiting.f_Insert().f_Future();
		auto Result = co_await fg_Move(Future).f_Timeout(_Timeout, "Timed out waiting for a change").f_Wrap();

		co_return !!Result;
	}

	// Checks _fDone again each time the state changes, until it returns true or _Timeout passes
	TCUnsafeFuture<void> CTestStateChanges::f_WaitFor(CStr _Description, fp64 _Timeout, TCFunction<bool ()> _fDone)
	{
		NTime::CStopwatch Stopwatch(true);
		while (true)
		{
			umint Generation = m_Generation;
			if (_fDone())
				co_return {};

			if (!co_await f_WaitForChange(Generation, _Timeout - Stopwatch.f_GetTime()))
				co_return DMibErrorInstance("Timed out waiting for {}"_f << _Description);
		}
	}

	// Calls f_Changed of _pChanges for each change notification of the AppManager, such as one for a new status or version of an application
	auto CAppManagerTestHelper::fs_SignalApplicationChanges(TCDistributedActor<CAppManagerInterface> _Interface, TCSharedPointer<CTestStateChanges> _pChanges)
		-> TCFuture<TCActorSubscriptionWithID<>>
	{
		co_return co_await _Interface.f_CallActor(&CAppManagerInterface::f_SubscribeChangeNotifications)
			(
				CAppManagerInterface::CSubscribeChangeNotifications
				{
					.m_fOnNotification = g_ActorFunctor / [_pChanges](CAppManagerInterface::COnChangeNotificationParams _Params) -> TCFuture<void>
					{
						_pChanges->f_Changed();
						co_return {};
					}
					, .m_bWaitForNotification = false
				}
			)
		;
	}

#ifndef DPlatformFamily_Windows
	// Kills the process whose ID a test command wrote to _CommandIDPath, and returns whether it still ran. A command that hasn't written its ID
	// yet, or that is gone or a zombie, didn't run. The ID file is deleted once the command is gone or killed, so a later call, as the cleanup of
	// the test, doesn't signal a process that reused the ID. The ID can only be reused between the check and the kill of one call, which take
	// milliseconds, while a test runs a few seconds.
	TCFuture<bool> CAppManagerTestHelper::fs_KillCommandIfRunning(CStr _CommandIDPath)
	{
		co_return co_await
			(
				g_Dispatch / [_CommandIDPath]() -> TCFuture<bool>
				{
					co_await ECoroutineFlag_CaptureExceptions;

					if (!CFile::fs_FileExists(_CommandIDPath))
						co_return false;

					CStr CommandID = CFile::fs_ReadStringFromFile(_CommandIDPath).f_Trim();
					if (CommandID.f_IsEmpty())
						co_return false;

					CStr StdOut;
					CStr StdErr;
					uint32 ExitCode = 0;
					if (!CProcessLaunch::fs_LaunchBlock("/bin/ps", fg_CreateVector<CStr>("-o", "stat=", "-p", CommandID), StdOut, StdErr, ExitCode))
						co_return DMibErrorInstance("Failed to launch ps: {}"_f << StdErr);

					CStr ProcessState = StdOut.f_Trim();
					if (ProcessState.f_IsEmpty() || ProcessState.f_StartsWith("Z"))
					{
						CFile::fs_DeleteFile(_CommandIDPath);
						co_return false;
					}

					if (!CProcessLaunch::fs_LaunchBlock("/bin/kill", fg_CreateVector<CStr>("-9", CommandID), StdOut, StdErr, ExitCode))
						co_return DMibErrorInstance("Failed to launch kill: {}"_f << StdErr);

					CFile::fs_DeleteFile(_CommandIDPath);
					co_return true;
				}
			)
		;
	}
#endif

	CStr const &CAppManagerTestHelper::CAppManagerInfo::f_GetHostID() const
	{
		return TCMap<CStr, CAppManagerInfo>::fs_GetKey(*this);
	}

	CAppManagerTestHelper::CState::CState(CStr const &_RootDirectory, EOption _Options, fp64 _Timeout)
		: m_RootDirectory(m_ProgramDirectory / _RootDirectory)
		, m_Options(_Options)
		, m_Timeout(_Timeout)
		, m_VersionManagerHelper(m_ProgramDirectory / "TestApps/VersionManager", NFile::gc_IdealNetworkQueueSize, _Timeout)
	{
		fg_TestAddCleanupPath(m_RootDirectory);

#ifdef DPlatformFamily_Windows
		AllocConsole();
		SetConsoleCtrlHandler(nullptr, true);
#endif
	}

	CAppManagerTestHelper::CAppManagerTestHelper(CStr const &_RootDirectory, EOption _Options, fp64 _Timeout)
		: m_pState(fg_Construct(_RootDirectory, _Options, _Timeout))
	{
	}

	CAppManagerTestHelper::CState::~CState()
	{
		if (m_LaunchHelper)
			m_LaunchHelper->f_BlockDestroy();

		if (m_TrustManager)
			m_TrustManager->f_BlockDestroy();
	}

	CStr CAppManagerTestHelper::f_RootDirectory()
	{
		auto &State = *m_pState;

		return State.m_RootDirectory;
	}

	// Test cleanup can move the helper while a coroutine is suspended. Keep the shared state alive so the resume check can
	// detect that cleanup has started even after the move.
	CFutureCoroutineContextOnResumeScopeAwaiter CAppManagerTestHelper::fp_CheckDestroyedOnResume() const
	{
		return fg_OnResume
			(
				[pState = m_pState]() -> NException::CExceptionPointer
				{
					if (pState->m_bDestroyed)
						return DMibErrorInstance("AppManager test helper cleanup has started");

					return {};
				}
			)
		;
	}

	TCFuture<NStr::CStr> CAppManagerTestHelper::f_LaunchTool(NStr::CStr _Executable, NContainer::TCVector<NStr::CStr> _Params, NStr::CStr _WorkingDir)
	{
		auto &State = *m_pState;
		auto CheckDestroy = co_await fp_CheckDestroyedOnResume();

		if (State.m_Options & EOption_EnableOtherOutput)
		{
			_Params.f_Insert("--log-to-stderr");

			if (!(fg_TestAnsiEncodingFlags() & NCommandLine::EAnsiEncodingFlag_Color))
				_Params.f_Insert("--no-color");
		}

		auto SimpleLaunch = CProcessLaunchActor::CSimpleLaunch(_Executable, _Params, _WorkingDir, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode);

		if (State.m_Options & EOption_EnableOtherOutput)
			SimpleLaunch.m_ToLog |= CProcessLaunchActor::ELogFlag_Error | CProcessLaunchActor::ELogFlag_StdErr | CProcessLaunchActor::ELogFlag_Info;

		co_return (co_await CProcessLaunchActor::fs_LaunchSimple(fg_Move(SimpleLaunch)).f_Timeout(State.m_Timeout, "Timed out waiting for tool launch: {} {vs}"_f << _Executable << _Params))
			.f_GetStdOut()
		;
	}

	TCFuture<CProcessLaunchActor::CSimpleLaunchResult> CAppManagerTestHelper::f_LaunchSimple(NStr::CStr _Executable, NContainer::TCVector<NStr::CStr> _Params, NStr::CStr _WorkingDir)
	{
		auto &State = *m_pState;
		auto CheckDestroy = co_await fp_CheckDestroyedOnResume();

		if (State.m_Options & EOption_EnableOtherOutput)
		{
			_Params.f_Insert("--log-to-stderr");

			if (!(fg_TestAnsiEncodingFlags() & NCommandLine::EAnsiEncodingFlag_Color))
				_Params.f_Insert("--no-color");
		}

		auto SimpleLaunch = CProcessLaunchActor::CSimpleLaunch(_Executable, _Params, _WorkingDir, CProcessLaunchActor::ESimpleLaunchFlag_None);

		if (State.m_Options & EOption_EnableOtherOutput)
			SimpleLaunch.m_ToLog |= CProcessLaunchActor::ELogFlag_OtherError | CProcessLaunchActor::ELogFlag_StdErr | CProcessLaunchActor::ELogFlag_Info;

		co_return (co_await CProcessLaunchActor::fs_LaunchSimple(fg_Move(SimpleLaunch)).f_Timeout(State.m_Timeout, "Timed out waiting for tool launch: {} {vs}"_f << _Executable << _Params));
	}

	TCFuture<void> CAppManagerTestHelper::f_Destroy()
	{
		auto &State = *m_pState;
		State.m_bDestroyed = true;

		TCFutureVector<void> Destroys;
		for (auto &Info : State.m_AppManagerInfos)
		{
			if (!Info.m_Launch)
				continue;

			Info.m_Launch->f_Destroy() > Destroys;
		}

		[[maybe_unused]] auto Result = co_await fg_AllDone(Destroys);

		{
			TCFutureVector<void> FileChangeDestroys;
			for (auto &Subscription : State.m_FileChangeSubscriptions)
				Subscription->f_Destroy() > FileChangeDestroys;
			State.m_FileChangeSubscriptions.f_Clear();

			co_await fg_AllDone(FileChangeDestroys).f_Wrap() > fg_LogError("Test", "Failed to unsubscribe from file changes");
		}

		if (State.m_FileChangeNotificationActor)
			co_await fg_Move(State.m_FileChangeNotificationActor).f_Destroy();

		if (State.m_LaunchHelper)
			co_await fg_Move(State.m_LaunchHelper).f_Destroy();

		if (State.m_TrustManager)
			co_await fg_Move(State.m_TrustManager).f_Destroy();

		if (State.m_LogForwarder)
			co_await fg_Move(State.m_LogForwarder).f_Destroy();

		co_return {};
	}

	namespace
	{
		using CTrustInterfacePtr = TCSharedPointer<TCDistributedActorInterfaceWithID<CDistributedActorTrustManagerInterface>>;

		TCFuture<void> fg_SetupAppManagerConnection(CTrustInterfacePtr _pServerTrust, CTrustInterfacePtr _pClientTrust, CDistributedActorTrustManager_Address _ServerAddress, fp64 _Timeout)
		{
			auto Ticket = co_await _pServerTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_GenerateConnectionTicket)
				(CDistributedActorTrustManagerInterface::CGenerateConnectionTicket{_ServerAddress})
			;

			co_await _pClientTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddClientConnection)
				(CDistributedActorTrustManagerInterface::CAddClientConnection{.m_TrustTicket = Ticket.m_Ticket, .m_Timeout = _Timeout})
			;

			co_return {};
		}

		auto fg_SetupVersionManagerTrust
			(
				CTrustInterfacePtr _pAppManagerTrust
				, CTrustInterfacePtr _pVersionManagerTrust
				, CDistributedActorTrustManager_Address _VersionManagerAddress
				, CStr _AppManagerHostID
				, CStr _VersionManagerHostID
				, fp64 _Timeout
			)
			-> TCFuture<void>
		{
			auto [Ticket, _, _] = co_await
				(
					_pVersionManagerTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_GenerateConnectionTicket)
					(CDistributedActorTrustManagerInterface::CGenerateConnectionTicket{_VersionManagerAddress})
					+ _pVersionManagerTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)
					(CAppManagerTestHelper::fs_Permissions(_AppManagerHostID, TCMap<CStr, CPermissionRequirements>{{"Application/ReadAll", {}}}))
					+ _pAppManagerTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_AllowHostsForNamespace)
					(CAppManagerTestHelper::fs_NamespaceHosts(CVersionManager::mc_pDefaultNamespace, TCSet<CStr>{_VersionManagerHostID}))
				)
			;

			co_await _pAppManagerTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddClientConnection)
				(CDistributedActorTrustManagerInterface::CAddClientConnection{.m_TrustTicket = Ticket.m_Ticket, .m_Timeout = _Timeout})
			;

			co_return {};
		}

		auto fg_SetupCloudManagerTrust
			(
				CTrustInterfacePtr _pAppManagerTrust
				, CTrustInterfacePtr _pCloudManagerTrust
				, CDistributedActorTrustManager_Address _CloudManagerAddress
				, CStr _AppManagerHostID
				, CStr _CloudManagerHostID
				, CStr _TestHostID
				, fp64 _Timeout
			)
			-> TCFuture<void>
		{
			auto [Ticket, _, _, _, _] = co_await
				(
					_pCloudManagerTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_GenerateConnectionTicket)
					(CDistributedActorTrustManagerInterface::CGenerateConnectionTicket{_CloudManagerAddress})
					+ _pCloudManagerTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)
					(
						CAppManagerTestHelper::fs_Permissions
						(
							_AppManagerHostID
							, TCMap<CStr, CPermissionRequirements>
							{
								{"CloudManager/RegisterAppManager", {}}
								, {"CloudManager/ReportSensorReadings", {}}
								, {"CloudManager/ReportSensorReadingsOnBehalfOf/All", {}}
								, {"CloudManager/ReportLogEntries", {}}
								, {"CloudManager/ReportLogEntriesOnBehalfOf/All", {}}
							}
						)
					)
					+ _pAppManagerTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)
					(
						CAppManagerTestHelper::fs_Permissions
						(
							_TestHostID
							, TCMap<CStr, CPermissionRequirements>
							{
								{"AppManager/VersionAppAll", {}}
								, {"AppManager/CommandAll", {}}
								, {"AppManager/AppAll", {}}
								, {"AppManager/EnvironmentAll", {}}
							}
						)
					)
					+ _pAppManagerTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)
					(
						CAppManagerTestHelper::fs_Permissions
						(
							_CloudManagerHostID
							, TCMap<CStr, CPermissionRequirements>
							{
								{"AppManager/Command/ApplicationSubscribeChanges", {}}
								, {"AppManager/Command/ApplicationSubscribeUpdates", {}}
								, {"AppManager/AppAll", {}}
							}
						)
					)
					+ _pAppManagerTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_AllowHostsForNamespace)
					(CAppManagerTestHelper::fs_NamespaceHosts(CCloudManager::mc_pDefaultNamespace, TCSet<CStr>{_CloudManagerHostID}))
				)
			;

			co_await _pAppManagerTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddClientConnection)
				(CDistributedActorTrustManagerInterface::CAddClientConnection{.m_TrustTicket = Ticket.m_Ticket, .m_Timeout = _Timeout})
			;

			co_return {};
		}
	}

	TCFuture<void> CAppManagerTestHelper::f_SetupTrust()
	{
		auto &State = *m_pState;
		auto CheckDestroy = co_await fp_CheckDestroyedOnResume();

		TCFutureVector<void> InitialTrustResults;
		for (auto &AppManager : State.m_AppManagerInfos)
		{
			auto pAppManagerTrust = AppManager.m_pTrustInterface;
			auto &AppManagerTrust = *pAppManagerTrust;
			CStr AppManagerHostID = AppManager.f_GetHostID();
			auto TrustAppManagers = State.m_AppManagerHosts;
			TrustAppManagers.f_Remove(AppManagerHostID);
			if (!TrustAppManagers.f_IsEmpty())
			{
				AppManagerTrust.f_CallActor(&CDistributedActorTrustManagerInterface::f_AllowHostsForNamespace)
					(fs_NamespaceHosts("com.malterlib/Cloud/AppManagerCoordination", TrustAppManagers))
					> InitialTrustResults
				;
			}

			State.m_TrustManager.f_CallActor(&CDistributedActorTrustManager::f_AllowHostsForNamespace)
				(CAppManagerInterface::mc_pDefaultNamespace, TCSet<CStr>{AppManagerHostID}, mc_WaitForSubscriptions)
				> InitialTrustResults
			;
		}

		DMibTestMark;
		co_await fg_AllDone(InitialTrustResults).f_Timeout(State.m_Timeout, "Timed out waiting for initial trust setup");

		TCFutureVector<void> SetupTrustResults;

		// Trust between app managers
		for (auto &AppManager : State.m_AppManagerInfos)
		{
			auto pAppManagerTrust = AppManager.m_pTrustInterface;
			CStr AppManagerHostID = AppManager.f_GetHostID();

			for (auto &AppManagerInner : State.m_AppManagerInfos)
			{
				CStr AppManagerHostIDInner = AppManagerInner.f_GetHostID();
				if (AppManagerHostIDInner == AppManagerHostID)
					continue;

				auto pAppManagerTrustInner = AppManagerInner.m_pTrustInterface;

				fg_SetupAppManagerConnection(pAppManagerTrust, pAppManagerTrustInner, AppManager.m_Address, State.m_Timeout) > SetupTrustResults;
			}
		}

		for (auto &AppManager : State.m_AppManagerInfos)
		{
			auto pAppManagerTrust = AppManager.m_pTrustInterface;
			auto pCloudManagerTrust = State.m_CloudManagerLaunch->m_pTrustInterface;
			CStr AppManagerHostID = AppManager.f_GetHostID();

			if (State.m_Options & EOption_EnableVersionManager)
			{
				auto pVersionManagerTrust = State.m_VersionManagerLaunch->m_pTrustInterface;

				fg_SetupVersionManagerTrust(pAppManagerTrust, pVersionManagerTrust, State.m_VersionManagerServerAddress, AppManagerHostID, State.m_VersionManagerHostID, State.m_Timeout)
					> SetupTrustResults
				;
			}

			fg_SetupCloudManagerTrust
				(
					pAppManagerTrust
					, pCloudManagerTrust
					, State.m_CloudManagerServerAddress
					, AppManagerHostID
					, State.m_CloudManagerHostID
					, State.m_TestHostID
					, State.m_Timeout
				)
				> SetupTrustResults
			;
		}
		DMibTestMark;
		co_await fg_AllDone(SetupTrustResults).f_Timeout(State.m_Timeout, "Timed out waiting for trust setup");

		DMibTestMark;
		for (NTime::CStopwatch Stopwatch(true); true; co_await fg_Timeout(1.0))
		{
			bool bAllFinished = true;
			CStr VersionManagers;
			CStr CloudManagers;

			TCFutureMap<CStr, CStr> VersionManagerListResults;
			TCFutureMap<CStr, CStr> CloudManagerListResults;
			for (auto &AppManager : State.m_AppManagerInfos)
			{
				CStr ExecutableName = AppManager.m_RootDirectory / "AppManager";
#ifdef DPlatformFamily_Windows
				ExecutableName += ".exe";
#endif
				f_LaunchTool(ExecutableName, {"--version-manager-list", "--no-color", "--table-type", "tab-separated"}) > VersionManagerListResults[AppManager.m_Name];
				f_LaunchTool(ExecutableName, {"--cloud-manager-list", "--no-color", "--table-type", "tab-separated"}) > CloudManagerListResults[AppManager.m_Name];
			}

			auto [VersionManagerLists, CloudManagerLists] = co_await (fg_AllDone(VersionManagerListResults) + fg_AllDone(CloudManagerListResults));

			for (auto &AppManager : State.m_AppManagerInfos)
			{
				CStr const &AppManagerVersionManagers = VersionManagerLists[AppManager.m_Name];
				CStr const &AppManagerCloudManagers = CloudManagerLists[AppManager.m_Name];

				VersionManagers += "{}:\n{}\n"_f << AppManager.m_Name << AppManagerVersionManagers;
				CloudManagers += "{}:\n{}\n"_f << AppManager.m_Name << AppManagerCloudManagers;

				if (AppManagerVersionManagers.f_SplitLine<true>().f_GetLen() < 1 || AppManagerCloudManagers.f_SplitLine<true>().f_GetLen() < 1)
					bAllFinished = false;
			}

			if (bAllFinished)
				break;

			if (Stopwatch.f_GetTime() > State.m_Timeout / 2)
				DMibError("Timed out waiting for version manager and cloud manager subscriptions:\nVersionManagers: {}\nCloudManagers: {}"_f << VersionManagers << CloudManagers);
		}
		DMibTestMark;

		co_return {};
	}

	TCFuture<void> CAppManagerTestHelper::f_InstallTestApp(CStr _Name, CStr _Tag, CStr _Group, CStr _VersionManagerApplication)
	{
		auto &State = *m_pState;
		auto CheckDestroy = co_await fp_CheckDestroyedOnResume();

		TCFutureVector<void> AddAppResults;
		for (auto &AppManager : State.m_AppManagerInfos)
		{
			if (State.m_Options & EOption_LaunchTestAppInApp)
			{
				if (_VersionManagerApplication == "TestApp")
				{
					CStr ExecutableName = AppManager.m_RootDirectory / "App" / _Name / "TestApp";
#ifdef DPlatformFamily_Windows
					ExecutableName += ".exe";
#endif
					State.m_InProcessLaunchScopes.f_Insert(fg_AppManager_RegisterInProcessFactory(ExecutableName, &fg_ConstructApp_TestApp));
				}
			}

			if (State.m_Options & EOption_EnableVersionManager)
			{
				CAppManagerInterface::CApplicationAdd Add;
				CAppManagerInterface::CApplicationSettings Settings;
				Settings.m_VersionManagerApplication = _VersionManagerApplication;
				Settings.m_AutoUpdate = true;
				Settings.m_UpdateTags = TCSet<CStr>{_Tag};
				Settings.m_UpdateGroup = _Group;
				Settings.m_LaunchInProcess = (State.m_Options & EOption_LaunchTestAppInApp) != EOption_None;
				Add.m_Version = State.m_PackageInfo.m_VersionID;

				AppManager.m_Interface.f_CallActor(&CAppManagerInterface::f_Add)(_Name, Add, Settings) > AddAppResults;
			}
			else
			{
				if (_VersionManagerApplication != "TestApp")
					DMibError("Only know about archive for TestApp");

				DMibTestMark;
				TCVector<CStr> Params =
					{
						"--application-add"
						, "--force-overwrite"
						, "--from-file"
						, State.m_TestAppArchive
						, "--name"
						, _Name
						, "--update-tags"
						, _Tag
						, "--update-group"
						, _Group
					}
				;

				if (State.m_Options & EOption_LaunchTestAppInApp)
					Params.f_Insert("--launch-in-process");

				TCPromise<void> LaunchPromise;
				f_LaunchTool(AppManager.m_RootDirectory / "AppManager", Params, AppManager.m_RootDirectory) > LaunchPromise.f_ReceiveAny();
				LaunchPromise.f_Future() > AddAppResults;
			}
		}
		DMibTestMark;
		co_await fg_AllDone(AddAppResults).f_Timeout(State.m_Timeout, "Timed out waiting for installing test apps");

		co_return {};
	}

	TCFuture<void> CAppManagerTestHelper::f_CheckCloudManager(umint _Sequence)
	{
		auto &State = *m_pState;
		auto CheckDestroy = co_await fp_CheckDestroyedOnResume();

		DMibTestPath("CloudManager{}"_f << _Sequence);

		auto AppManagers = co_await State.m_CloudManager.f_CallActor(&CCloudManager::f_EnumAppManagers)().f_Timeout(State.m_Timeout, "Timed out waiting for app manager enumeration 1");
		NTime::CStopwatch Stopwatch{true};
		while (AppManagers.f_GetLen() < State.m_nAppManagers && Stopwatch.f_GetTime() < State.m_Timeout)
			AppManagers = co_await State.m_CloudManager.f_CallActor(&CCloudManager::f_EnumAppManagers)().f_Timeout(State.m_Timeout, "Timed out waiting for app manager enumeration 2");
		DMibExpect(AppManagers.f_GetLen(), ==, State.m_nAppManagers);

		NStr::CStr HostName = NProcess::NPlatform::fg_Process_GetFullyQualiedHostName();
		TCSet<CStr> ExpectedAppManagers;
		for (auto &Info : State.m_AppManagerInfos)
			ExpectedAppManagers[("{}/{}:{}"_f << Info.f_GetHostID() << HostName << (Info.m_RootDirectory)).f_GetStr()];

		TCSet<CStr> ActualAppManagers;
		for (auto &AppManager : AppManagers)
			ActualAppManagers[("{}/{}:{}"_f << AppManagers.fs_GetKey(AppManager) << AppManager.m_HostName << AppManager.m_ProgramDirectory).f_GetStr()];

		DMibExpect(ActualAppManagers, ==, ExpectedAppManagers);

		auto Applications = co_await State.m_CloudManager.f_CallActor(&CCloudManager::f_EnumApplications)().f_Timeout(State.m_Timeout, "Timed out waiting for app manager enumeration 3");

		auto fApplicationsDone = [&]()
			{
				if (Applications.f_GetLen() < State.m_nAppManagers)
					return false;

				for (auto &Application : Applications)
				{
					if (Application.m_ApplicationInfo.m_Status != "Launched")
						return false;
				}

				return true;
			}
		;

		while (!fApplicationsDone() && Stopwatch.f_GetTime() < State.m_Timeout)
		{
			co_await fg_Timeout(0.005);
			Applications = co_await State.m_CloudManager.f_CallActor(&CCloudManager::f_EnumApplications)().f_Timeout(State.m_Timeout, "Timed out waiting for app manager enumeration 4");
		}

		DMibExpect(Applications.f_GetLen(), ==, State.m_nAppManagers);

		for (auto &Application : Applications)
		{
			auto &ApplicationKey = Applications.fs_GetKey(Application);
			DMibExpect(ApplicationKey.m_Name, ==, "TestApp")(ETestFlag_Aggregated);
			DMibExpect(Application.m_ApplicationInfo.m_Status, ==, "Launched")(ETestFlag_Aggregated);
		}

		co_return {};
	}

	TCFuture<void> CAppManagerTestHelper::f_StopCloudManager()
	{
		auto &State = *m_pState;
		auto CheckDestroy = co_await fp_CheckDestroyedOnResume();

		if (State.m_CloudManagerLaunch)
			co_await State.m_CloudManagerLaunch->f_Destroy();
		State.m_CloudManagerLaunch.f_Clear();

		co_return {};
	}

	TCFuture<void> CAppManagerTestHelper::f_StartCloudManager()
	{
		auto &State = *m_pState;
		auto CheckDestroy = co_await fp_CheckDestroyedOnResume();

		State.m_CloudManagerLaunch = co_await State.m_LaunchHelper
			(
				&CDistributedApp_LaunchHelper::f_LaunchInProcess
				, "CloudManager"
				, State.m_CloudManagerDirectory
				, &fg_ConstructApp_CloudManager
				, NContainer::TCVector<NStr::CStr>{}
			)
			.f_Timeout(State.m_Timeout, "Timed out waiting for cloud manager launch")
		;

		co_return {};
	}

	TCVector<CStr> CAppManagerTestHelper::fp_AppManagerParams() const
	{
		auto &State = *m_pState;

		TCVector<CStr> Params;
		if (State.m_Options & EOption_EnableOtherOutput)
			Params.f_Insert("--log-launches-to-stderr");

		Params.f_Insert("--auto-update-delay=0.001"); // Make auto update faster

		if (State.m_Options & EOption_DisableDiskMonitoring)
			Params.f_Insert("--host-monitor-interval=0.0");

		if (State.m_Options & EOption_DisablePatchMonitoring)
			Params.f_Insert("--host-monitor-patch-interval=0.0");

		if (State.m_Options & EOption_DisableApplicationStatusSensors)
			Params.f_Insert("--application-status-sensors=false");

		if (State.m_Options & EOption_DisableEncryptionStatusSensors)
			Params.f_Insert("--encryption-status-sensors=false");

		Params.f_Insert(State.m_ExtraAppManagerParams);

		return Params;
	}

	// Calls f_Changed of _pChanges each time a file named _FileName below the root directory of the test changes, such as the state file of an
	// AppManager
	TCFuture<void> CAppManagerTestHelper::f_SignalFileChanges(TCSharedPointer<CTestStateChanges> _pChanges, CStr _FileName)
	{
		auto &State = *m_pState;
		auto CheckDestroy = co_await fp_CheckDestroyedOnResume();

		if (!State.m_FileChangeNotificationActor)
			State.m_FileChangeNotificationActor = fg_Construct();

		auto Subscription = co_await State.m_FileChangeNotificationActor
			(
				&CFileChangeNotificationActor::f_RegisterForChanges
				, State.m_RootDirectory
				, EFileChange_All
				, g_ActorFunctor / [_pChanges, _FileName](TCVector<CFileChangeNotification::CNotification> _Changes) -> TCFuture<void>
				{
					for (auto &Change : _Changes)
					{
						if (Change.m_Path.f_Find(_FileName) >= 0 || Change.m_PathFrom.f_Find(_FileName) >= 0)
						{
							_pChanges->f_Changed();
							break;
						}
					}

					co_return {};
				}
				, CFileChangeNotificationActor::CCoalesceSettings{.m_Delay = 0.0}
			)
			.f_Timeout(State.m_Timeout, "Timed out watching files")
		;
		State.m_FileChangeSubscriptions.f_Insert(fg_Move(Subscription));

		co_return {};
	}

	TCFuture<void> CAppManagerTestHelper::f_StopAppManager(CStr _HostID)
	{
		auto &State = *m_pState;
		auto CheckDestroy = co_await fp_CheckDestroyedOnResume();
		auto &AppManager = State.m_AppManagerInfos[_HostID];

		if (AppManager.m_Launch)
			co_await AppManager.m_Launch->f_Destroy();
		AppManager.m_Launch.f_Clear();

		co_return {};
	}

	TCFuture<void> CAppManagerTestHelper::f_StartAppManager(CStr _HostID)
	{
		auto &State = *m_pState;
		auto CheckDestroy = co_await fp_CheckDestroyedOnResume();
		auto &AppManager = State.m_AppManagerInfos[_HostID];

		AppManager.m_Launch = co_await State.m_LaunchHelper
			(
				&CDistributedApp_LaunchHelper::f_LaunchInProcess
				, AppManager.m_Name
				, AppManager.m_RootDirectory
				, &fg_ConstructApp_AppManager
				, fp_AppManagerParams()
			)
			.f_Timeout(State.m_Timeout, "Timed out waiting for app manager launch")
		;
		AppManager.m_pTrustInterface = AppManager.m_Launch->m_pTrustInterface;
		AppManager.m_Interface = co_await State.m_Subscriptions->f_SubscribeFromHostAsync<CAppManagerInterface>(_HostID);

		co_return {};
	}

	TCFuture<void> CAppManagerTestHelper::fp_SetupCloudClientTrust()
	{
		auto &State = *m_pState;
		auto CheckDestroy = co_await fp_CheckDestroyedOnResume();

		DMibTestMark;
		State.m_CloudClientHostID = (co_await f_LaunchTool(State.m_CloudClientDirectory + "/MalterlibCloud", fg_CreateVector<CStr>("--trust-host-id"))).f_Trim();
		if (State.m_Options & EOption_EnableVersionManager)
		{
			auto Ticket = co_await State.m_VersionManagerLaunch->m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_GenerateConnectionTicket)
				(CDistributedActorTrustManagerInterface::CGenerateConnectionTicket{State.m_VersionManagerServerAddress})
				.f_Timeout(State.m_Timeout, "Timed out waiting for version manager ticket generation (cloud client)")
			;
			DMibTestMark;
			co_await f_LaunchTool
				(
					State.m_CloudClientDirectory + "/MalterlibCloud"
					, {"--trust-connection-add", "--trusted-namespaces", _[CVersionManager::mc_pDefaultNamespace].f_ToString(nullptr), Ticket.m_Ticket.f_ToStringTicket()}
				)
			;
			DMibTestMark;
			co_await State.m_VersionManagerLaunch->m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)
				(fs_Permissions(State.m_CloudClientHostID, State.m_VersionManagerPermissionsForTest))
				.f_Timeout(State.m_Timeout, "Timed out waiting for version manager add permission (cloud clien)")
			;
		}
		{
			auto Ticket = co_await State.m_CloudManagerLaunch->m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_GenerateConnectionTicket)
				(CDistributedActorTrustManagerInterface::CGenerateConnectionTicket{State.m_CloudManagerServerAddress})
				.f_Timeout(State.m_Timeout, "Timed out waiting for cloud manager generate ticket (cloud client)")
			;
			DMibTestMark;
			co_await f_LaunchTool
				(
					State.m_CloudClientDirectory + "/MalterlibCloud"
					, {"--trust-connection-add", "--trusted-namespaces", _[CCloudManager::mc_pDefaultNamespace].f_ToString(nullptr), Ticket.m_Ticket.f_ToStringTicket()}
				)
			;
			DMibTestMark;
			co_await State.m_CloudManagerLaunch->m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)
				(fs_Permissions(State.m_CloudClientHostID, State.m_CloudManagerPermissionsForTest))
				.f_Timeout(State.m_Timeout, "Timed out waiting for cloud manager add permission (cloud client)")
			;
		}

		co_return {};
	}

	TCFuture<void> CAppManagerTestHelper::f_Setup(umint _nAppManagers)
	{
		auto &State = *m_pState;
		auto CheckDestroy = co_await fp_CheckDestroyedOnResume();

		State.m_nAppManagers = _nAppManagers;
		CProcessLaunch::fs_KillProcessesInDirectory("*", {}, State.m_RootDirectory, 10.0);

		for (umint iTry = 0; iTry < 5; ++iTry)
		{
			try
			{
				if (CFile::fs_FileExists(State.m_RootDirectory))
					CFile::fs_DeleteDirectoryRecursive(State.m_RootDirectory);
				break;
			}
			catch (NFile::CExceptionFile const &)
			{
			}
		}

		CFile::fs_CreateDirectory(State.m_RootDirectory);

		// Packaging the test application can take a while, so it runs while the applications start.
		State.m_TestAppArchive = State.m_RootDirectory / "TestApp.tar.zst";
		TCFuture<CVersionManagerHelper::CPackageInfo> CreatePackageResult = fg_CreateTestAppPackage
			(
				State.m_VersionManagerHelper
				, State.m_ProgramDirectory / "TestApps/TestApp"
				, State.m_TestAppArchive
			)
		;
		auto JoinCreatePackage = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto ToJoin = fg_Move(CreatePackageResult);
					if (!ToJoin.f_IsValid())
						co_return {};

					auto Result = co_await fg_Move(ToJoin).f_Wrap();
					if (!Result)
						DMibLogWithCategory(Test, Info, "Test app packaging of a failed setup failed: {}", Result.f_GetExceptionStr());

					co_return {};
				}
			)
		;

		State.m_LogForwarder = fg_Construct(fg_Construct(State.m_RootDirectory, !!(fg_TestAnsiEncodingFlags() & NCommandLine::EAnsiEncodingFlag_Color)), "Log Forwarder Actor");
		co_await State.m_LogForwarder(&CDistributedAppLogForwarder::f_StartMonitoring).f_Timeout(State.m_Timeout, "Timed out waiting for log forwarder to start");

		// The trust signer requires the same key setting as the launched production apps.
		State.m_TrustManager = State.m_TrustManagerState.f_TrustManager("TestHelper", {}, true, CActorDistributionCryptographySettings::fs_DefaultKeySetting());
		State.m_TestHostID = co_await State.m_TrustManager(&CDistributedActorTrustManager::f_GetHostID).f_Timeout(State.m_Timeout, "Timed out waiting for host id of trust manager");
		State.m_Subscriptions = fg_Construct(State.m_TrustManager);

		State.m_ServerAddress.m_URL = "wss://[UNIX(666):{}]/"_f << fg_GetSafeUnixSocketPath("{}/controller.sock"_f << State.m_RootDirectory);
		co_await State.m_TrustManager(&CDistributedActorTrustManager::f_AddListen, State.m_ServerAddress, 0).f_Timeout(State.m_Timeout, "Timed out waiting for listen addition");

		{
			CDistributedApp_LaunchHelperDependencies Dependencies;
			Dependencies.m_Address = State.m_ServerAddress.m_URL;
			Dependencies.m_TrustManager = State.m_TrustManager;
			Dependencies.m_DistributionManager = co_await State.m_TrustManager(&CDistributedActorTrustManager::f_GetDistributionManager).f_Timeout
				(
					State.m_Timeout
					, "Timed out waiting for distribution manager"
				)
			;

			NMib::NConcurrency::CDistributedActorSecurity Security;
			Security.m_AllowedIncomingConnectionNamespaces.f_Insert(CCloudManager::mc_pDefaultNamespace);
			Security.m_AllowedIncomingConnectionNamespaces.f_Insert(CAppManagerInterface::mc_pDefaultNamespace);
			Security.m_AllowedIncomingConnectionNamespaces.f_Insert(CVersionManager::mc_pDefaultNamespace);
			Security.m_AllowedIncomingConnectionNamespaces.f_Insert(CDistributedAppSensorReporter::mc_pDefaultNamespace);
			Security.m_AllowedIncomingConnectionNamespaces.f_Insert("com.malterlib/Cloud/AppManagerCoordination");

			co_await Dependencies.m_DistributionManager(&CActorDistributionManager::f_SetSecurity, Security).f_Timeout(State.m_Timeout, "Timed out waiting for set security");

			State.m_LaunchHelper = fg_ConstructActor<CDistributedApp_LaunchHelper>
				(
					Dependencies
					, (State.m_Options & EOption_EnableOtherOutput) != EOption_None
					, !(fg_TestAnsiEncodingFlags() & NCommandLine::EAnsiEncodingFlag_Color)
				)
			;
		}
		// The version manager, the cloud manager and the AppManagers launch at the same time.
		TCFuture<CDistributedApp_LaunchInfo> VersionManagerLaunchResult;
		if (State.m_Options & EOption_EnableVersionManager)
		{
			// Launch VersionManager
			State.m_VersionManagerDirectory = State.m_RootDirectory + "/VersionManager";
			CFile::fs_CreateDirectory(State.m_VersionManagerDirectory);
			CFile::fs_DiffCopyFileOrDirectory(State.m_ProgramDirectory + "/TestApps/VersionManager", State.m_VersionManagerDirectory, nullptr);

			VersionManagerLaunchResult = State.m_LaunchHelper
				(
					&CDistributedApp_LaunchHelper::f_LaunchInProcess
					, "VersionManager"
					, State.m_VersionManagerDirectory
					, &fg_ConstructApp_VersionManager
					, NContainer::TCVector<NStr::CStr>{}
				)
				.f_Timeout(State.m_Timeout, "Timed out waiting for version manager launch")
			;
		}
		TCFuture<void> CloudManagerLaunchResult;
		{
			// Launch CloudManager
			State.m_CloudManagerDirectory = State.m_RootDirectory + "/CloudManager";
			CFile::fs_CreateDirectory(State.m_CloudManagerDirectory);
			CFile::fs_DiffCopyFileOrDirectory(State.m_ProgramDirectory + "/TestApps/CloudManager", State.m_CloudManagerDirectory, nullptr);

			NCloudManager::g_MaxDatabaseSize = constant_uint64(1) * 1024 * 1024 * 1024; // Limit due to asan for example taking too much memory

			CloudManagerLaunchResult = f_StartCloudManager();
		}
		{
			// Copy Cloud Client for debugging
			State.m_CloudClientDirectory = State.m_RootDirectory / "MalterlibCloud";
			CFile::fs_CreateDirectory(State.m_CloudClientDirectory);
			CFile::fs_DiffCopyFileOrDirectory(State.m_ProgramDirectory / "TestApps/MalterlibCloud", State.m_CloudClientDirectory, nullptr);
		}
		// Copy AppManagers to their directories
		{
			TCFutureVector<void> AppManagerLaunchesResults;
			for (umint iAppManager = 0; iAppManager < _nAppManagers; ++iAppManager)
			{
				auto BlockingActorCheckout = fg_BlockingActor();
				auto BlockingActor = BlockingActorCheckout.f_Actor();

				g_Dispatch(BlockingActor) / [=, RootDirectory = State.m_RootDirectory, ProgramDirectory = State.m_ProgramDirectory, BlockingActorCheckout = fg_Move(BlockingActorCheckout)]
					{
						CStr AppManagerDirectory = RootDirectory / ("AppManager{sf0,sl2}"_f << iAppManager);
						CFile::fs_CreateDirectory(AppManagerDirectory);
						CFile::fs_DiffCopyFileOrDirectory(ProgramDirectory / "TestApps/AppManager", AppManagerDirectory, nullptr);
					}
					> AppManagerLaunchesResults
				;
			}
			DMibTestMark;
			co_await fg_AllDone(AppManagerLaunchesResults);
		}
		{
			// Launch AppManagers
			TCFutureMap<umint, CDistributedApp_LaunchInfo> AppManagerLaunchesResults;

			for (umint iAppManager = 0; iAppManager < _nAppManagers; ++iAppManager)
			{
				CStr AppManagerName = "AppManager{sf0,sl2}"_f << iAppManager;
				CStr AppManagerDirectory = State.m_RootDirectory + "/" + AppManagerName;

				State.m_LaunchHelper(&CDistributedApp_LaunchHelper::f_LaunchInProcess, AppManagerName, AppManagerDirectory, &fg_ConstructApp_AppManager, fp_AppManagerParams())
					> AppManagerLaunchesResults[iAppManager]
				;
			}
			DMibTestMark;
			auto Results = co_await fg_AllDoneWrapped(AppManagerLaunchesResults).f_Timeout(State.m_Timeout, "Timed out waiting for app manager launches");
			for (auto &LaunchResult : Results)
			{
				umint iAppManager = Results.fs_GetKey(LaunchResult);

				auto &AppManager = State.m_AppManagerInfos[LaunchResult->m_HostID];
				State.m_AppManagerHosts[LaunchResult->m_HostID];
				AppManager.m_Launch = fg_Move(*LaunchResult);
				AppManager.m_pTrustInterface = AppManager.m_Launch->m_pTrustInterface;
				AppManager.m_Name = "AppManager{sf0,sl2}"_f << iAppManager;
				AppManager.m_RootDirectory = State.m_RootDirectory + "/" + AppManager.m_Name;
				AppManager.m_Address.m_URL = "wss://[UNIX(666):{}]/"_f << fg_GetSafeUnixSocketPath("{}/appmanager.sock"_f << AppManager.m_RootDirectory);
			}
		}
		if (State.m_Options & EOption_EnableVersionManager)
		{
			State.m_VersionManagerLaunch = co_await fg_Move(VersionManagerLaunchResult);
			DMibExpect(State.m_VersionManagerLaunch->m_HostID, !=, "");
		}
		{
			co_await fg_Move(CloudManagerLaunchResult);
			DMibExpect(State.m_CloudManagerLaunch->m_HostID, !=, "");
		}
		if (State.m_Options & EOption_EnableVersionManager)
		{
			State.m_VersionManagerHostID = State.m_VersionManagerLaunch->m_HostID;

			// Add listen socket that app managers can connect to
			State.m_VersionManagerServerAddress.m_URL = fg_Format("wss://[UNIX(666):{}]/", fg_GetSafeUnixSocketPath("{}/versionmanager.sock"_f << State.m_VersionManagerDirectory));
			DMibTestMark;
			co_await State.m_VersionManagerLaunch->m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddListen)
				(CDistributedActorTrustManagerInterface::CAddListen{.m_Address = State.m_VersionManagerServerAddress})
				.f_Timeout(State.m_Timeout, "Timed out waiting for version manager add listen")
			;
		}
		{
			// Setup CloudMangaer
			State.m_CloudManagerHostID = State.m_CloudManagerLaunch->m_HostID;
			// Add listen socket that app managers can connect to
			State.m_CloudManagerServerAddress.m_URL = fg_Format("wss://[UNIX(666):{}]/", fg_GetSafeUnixSocketPath("{}/cloudmanager.sock"_f << State.m_CloudManagerDirectory));
			DMibTestMark;
			co_await State.m_CloudManagerLaunch->m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddListen)
				(CDistributedActorTrustManagerInterface::CAddListen{.m_Address = State.m_CloudManagerServerAddress})
				.f_Timeout(State.m_Timeout, "Timed out waiting for cloud manager add listen")
			;
		}
		// The cloud client is only used by tests, so its trust is set up while the rest of the setup continues. It uses this helper and its
		// state, so a setup that fails waits for it before the test tears the helper down.
		TCFuture<void> CloudClientTrustResult = fp_SetupCloudClientTrust();
		auto JoinCloudClientTrust = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto ToJoin = fg_Move(CloudClientTrustResult);
					if (!ToJoin.f_IsValid())
						co_return {};

					auto Result = co_await fg_Move(ToJoin).f_Wrap();
					if (!Result)
						DMibLogWithCategory(Test, Info, "Cloud client trust setup of a failed setup failed: {}", Result.f_GetExceptionStr());

					co_return {};
				}
			)
		;

		if (State.m_Options & EOption_EnableVersionManager)
		{
			// Setup trust between VersionManager and Test
			DMibTestMark;
			co_await State.m_VersionManagerLaunch->m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)
				(fs_Permissions(State.m_TestHostID, State.m_VersionManagerPermissionsForTest))
				.f_Timeout(State.m_Timeout, "Timed out waiting for version manager add permission (version manager)")
			;
			DMibTestMark;
			co_await State.m_TrustManager
				(
					&CDistributedActorTrustManager::f_AllowHostsForNamespace
					, CVersionManager::mc_pDefaultNamespace
					, TCSet<CStr>{State.m_VersionManagerHostID}
					, mc_WaitForSubscriptions
				)
				.f_Timeout(State.m_Timeout, "Timed out waiting for test allow hosts for namespace (version manager)")
			;
		}
		{
			// Setup trust between CloudManager and Test
			DMibTestMark;
			co_await State.m_CloudManagerLaunch->m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)
				(fs_Permissions(State.m_TestHostID, State.m_CloudManagerPermissionsForTest))
				.f_Timeout(State.m_Timeout, "Timed out waiting for cloud manager add permission (test)")
			;
			DMibTestMark;
			co_await State.m_TrustManager
				(
					&CDistributedActorTrustManager::f_AllowHostsForNamespace
					, CCloudManager::mc_pDefaultNamespace
					, TCSet<CStr>{State.m_CloudManagerHostID}
					, mc_WaitForSubscriptions
				)
				.f_Timeout(State.m_Timeout, "Timed out waiting for test allow hosts for namespace (cloud manager)")
			;
		}

		if (State.m_Options & EOption_EnableVersionManager)
			State.m_VersionManager = co_await State.m_Subscriptions->f_SubscribeAsync<CVersionManager>();
		State.m_CloudManager = co_await State.m_Subscriptions->f_SubscribeAsync<CCloudManager>();

		{
			DMibTestMark;

			// Packaging isn't given a timeout of its own: the setup has to join it before the suite directory is removed, and the timeout of the
			// suite bounds it.
			State.m_PackageInfo = co_await fg_Move(CreatePackageResult);
			State.m_PackageInfo.m_VersionInfo.m_Tags["TestTag"];

			DMibTestMark;
			if (State.m_Options & EOption_EnableVersionManager)
			{
				co_await
					(
						g_Dispatch /
						[
							VersionManagerHelper = State.m_VersionManagerHelper
							, VersionManager = State.m_VersionManager
							, PackageInfo = State.m_PackageInfo
							, TestAppArchive = State.m_TestAppArchive
						]
						() -> TCFuture<void>
						{
							co_await VersionManagerHelper.f_Upload(VersionManager, "TestApp", PackageInfo.m_VersionID, PackageInfo.m_VersionInfo, TestAppArchive);
							co_return {};
						}
					)
					.f_Timeout(State.m_Timeout, "Timed out waiting for version manager upload of test package")
				;
			}
		}

		// Setup trust for AppManagers
		{
			TCFutureVector<void> ListenResults;
			for (auto &AppManager : State.m_AppManagerInfos)
			{
				AppManager.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddListen)
					(CDistributedActorTrustManagerInterface::CAddListen{.m_Address = AppManager.m_Address})
					> ListenResults
				;
			}

			DMibTestMark;
			co_await fg_AllDone(ListenResults).f_Timeout(State.m_Timeout, "Timed out waiting for app managers add listen");
		}

		DMibTestMark;
		co_await f_SetupTrust();
		DMibTestMark;
		if (_nAppManagers)
		{
			for (auto &AppManager : co_await State.m_Subscriptions->f_SubscribeMultipleAsync<CAppManagerInterface>(_nAppManagers))
			{
				auto HostID = AppManager->f_GetHostInfo().m_RealHostID;
				State.m_AppManagerInfos[HostID].m_Interface = fg_Move(AppManager);
			}
		}

		DMibTestMark;
		co_await f_InstallTestApp();
		DMibTestMark;
		co_await f_CheckCloudManager(0);
		DMibTestMark;
		// Each step of the trust setup has its own timeout, and a timeout here would leave it running
		co_await fg_Move(CloudClientTrustResult);
		DMibTestMark;

		co_return {};
	}
}
