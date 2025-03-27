// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Core>
#include <Mib/Concurrency/Actor/Timer>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Process/ProcessLaunchActor>
#include <Mib/Concurrency/DistributedAppInterfaceLaunch>
#include <Mib/Concurrency/DistributedTrustTestHelpers>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/DistributedAppInterface>
#include <Mib/Concurrency/DistributedActorTrustManagerProxy>
#include <Mib/Concurrency/DistributedAppLaunchHelper>
#include <Mib/Concurrency/DistributedActorTestHelpers>
#include <Mib/Cloud/KeyManager>
#include <Mib/Cloud/KeyManagerServer>
#include <Mib/Cloud/KeyManagerDatabases/EncryptedFile>
#include <Mib/Cloud/App/KeyManager>
#include <Mib/Cloud/SecretsManager>
#include <Mib/Cloud/SecretsManagerUpload>
#include <Mib/Cloud/SecretsManagerDownload>
#include <Mib/Cloud/App/SecretsManager>
#include <Mib/Cloud/CodeSigningManager>
#include <Mib/Cloud/App/CodeSigningManager>
#include <Mib/Cloud/FileTransfer>
#include <Mib/Cryptography/RandomID>
#include <Mib/Cryptography/Certificate>
#include <Mib/Cryptography/PublicCrypto>
#include <Mib/Cryptography/SignFiles>
#include <Mib/Cryptography/Timestamp>
#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Test/Exception>
#include <Mib/File/DirectorySync>
#include <Mib/File/DirectoryManifest>

#ifdef DPlatformFamily_Windows
#	include <Windows.h>
#endif

using namespace NMib;
using namespace NMib::NConcurrency;
using namespace NMib::NFile;
using namespace NMib::NStr;
using namespace NMib::NProcess;
using namespace NMib::NContainer;
using namespace NMib::NCryptography;
using namespace NMib::NCloud;
using namespace NMib::NStorage;
using namespace NMib::NAtomic;
using namespace NMib::NEncoding;
using namespace NMib::NNetwork;
using namespace NMib::NTest;

static fp64 gs_Timeout = 60.0 * gc_TimeoutMultiplier;

namespace NCodeSigningManagerTests
{
	TCFuture<CStr> fg_LaunchWithStdIn(CStr _Executable, TCVector<CStr> _Params, CStr _WorkingDir, TCVector<CStr> _StdInLines, fp64 _Timeout, bool _bAllOutput = false)
	{
		struct CProcessWithStdinResult
		{
			CStr m_AllOutput;
			CStr m_StdOut;
			CStr m_StdErr;
		};

		TCSharedPointer<CProcessWithStdinResult> pResult = fg_Construct();

		TCActor<CProcessLaunchActor> LaunchActor = fg_Construct();
		TCPromise<void> LaunchFinished;

		CProcessLaunchActor::CLaunch Launch(CProcessLaunchParams::fs_LaunchExecutable(_Executable, _Params, _WorkingDir, {}));

		if (fg_TestReportFlags() & ETestReportFlag_EnableLogs)
		{
			Launch.m_ToLog = CProcessLaunchActor::ELogFlag_Error | CProcessLaunchActor::ELogFlag_StdErr | CProcessLaunchActor::ELogFlag_StdOut;
			Launch.m_LogName = CFile::fs_GetFile(_Executable);
		}

		Launch.m_Params.m_fOnOutput = [LaunchActor, pResult, StdInBuffer = CStr(), nStdInIndex = umint(0), _StdInLines](EProcessLaunchOutputType _OutputType, CStr const &_Output) mutable
			{
				pResult->m_AllOutput += _Output;
				if (_OutputType == EProcessLaunchOutputType_StdErr)
					pResult->m_StdErr += _Output;
				else if (_OutputType == EProcessLaunchOutputType_StdOut)
					pResult->m_StdOut += _Output;

				StdInBuffer += _Output;

				if
				(
					(StdInBuffer.f_Find("Password        :") >= 0 || StdInBuffer.f_Find("Password (again):") >= 0 || StdInBuffer.f_Find("Password:") >= 0)
					&& nStdInIndex < _StdInLines.f_GetLen()
				)
				{
					StdInBuffer.f_Clear();
					LaunchActor(&CProcessLaunchActor::f_SendStdIn, _StdInLines[nStdInIndex] + "\n").f_DiscardResult();
					++nStdInIndex;
				}
			}
		;
		Launch.m_bWholeLineOutput = false;

		Launch.m_Params.m_fOnStateChange = [LaunchFinished, pResult](CProcessLaunchStateChangeVariant const &_State, fp64 _TimeSinceStart)
			{
				if (_State.f_GetTypeID() == EProcessLaunchState_Exited)
				{
					if (_State.f_Get<EProcessLaunchState_Exited>() != 0)
						LaunchFinished.f_SetException(DMibErrorInstance(pResult->m_AllOutput));
					else
						LaunchFinished.f_SetResult();
				}
				else if (_State.f_GetTypeID() == EProcessLaunchState_LaunchFailed)
					LaunchFinished.f_SetException(DMibErrorInstance(_State.f_Get<EProcessLaunchState_LaunchFailed>()));
			}
		;

		auto AsyncDestroyLaunchActor = co_await fg_AsyncDestroy(LaunchActor);
		auto LaunchSubscription = co_await LaunchActor(&CProcessLaunchActor::f_Launch, Launch, fg_CurrentActor());
		co_await LaunchFinished.f_MoveFuture().f_Timeout(_Timeout, "Timed out waiting for the command to finish");

		co_return fg_Move(_bAllOutput ? pResult->m_AllOutput : pResult->m_StdOut);
	}

	auto fg_SignFilesViaInterface
		(
			TCDistributedActor<CCodeSigningManager> _CodeSigningManager
			, CStr _InputPath
			, TCOptional<CStr> _Authority
			, TCOptional<CStr> _SigningCert
			, uint64 _QueueSize
			, fp64 _Timeout
		)
		-> TCFuture<CEJsonSorted>
	{
		TCActor<CFileTransferSend> UploadSend = fg_Construct(_InputPath, _QueueSize);
		auto DestroyUploadSend = co_await fg_AsyncDestroy(UploadSend);

		auto SendFiles = co_await UploadSend.f_Bind<&CFileTransferSend::f_SendFiles>(CFileTransferSend::CSendFilesOptions{.m_bIncludeRootDirectoryName = true});

		CCodeSigningManager::CSignFiles Request;
		Request.m_Authority = _Authority;
		Request.m_SigningCert = _SigningCert;
		Request.m_QueueSize = _QueueSize;

		TCAsyncGeneratorWithID<CCodeSigningManager::CDownloadFile> FilesGenerator = CFileTransferSendDownloadFile::fs_TranslateGenerator<CCodeSigningManager::CDownloadFile>
			(
				fg_Move(SendFiles.m_FilesGenerator)
			)
		;

		FilesGenerator.f_SetSubscription(fg_Move(SendFiles.m_Subscription));
		Request.m_FilesGenerator = fg_Move(FilesGenerator);

		auto UploadFuture = fg_Move(SendFiles.m_Result);

		auto SignResult = co_await
			(
				_CodeSigningManager.f_CallActor(&CCodeSigningManager::f_SignFiles)(fg_Move(Request)).f_Timeout(_Timeout, "Timed out waiting for the manager to accept the signing request")
			)
		;

		auto DestroySignResult = co_await fg_AsyncDestroy
			(
				[&] -> TCFuture<void>
				{
					auto fGetSignature = fg_Move(SignResult.m_fGetSignature);
					co_await fg_Move(fGetSignature).f_Destroy();
					co_return {};
				}
			)
		;

		co_await (fg_Move(UploadFuture) % "Could not upload the signing input");

		auto Signature = co_await (SignResult.m_fGetSignature() % "Could not retrieve the signature");

		if (co_await SignResult.m_fGetSignature().f_Wrap())
			co_return DMibErrorInstance("The manager returned a second signature for the same request");

		co_return fg_Move(Signature);
	}

	auto fg_CreateAndImportUser
		(
			CStr _ManagementManagerExe
			, CStr _ManagementManagerDirectory
			, TCDistributedActor<CDistributedActorTrustManagerInterface> _ManagementTrust
			, TCVector<TCDistributedActor<CDistributedActorTrustManagerInterface>> _SecretsManagerTrusts
			, CStr _UserName
			, CStr _Password
			, fp64 _Timeout
		)
		-> TCFuture<CStr>
	{
		CStr UserID = fg_RandomID();

		co_await _ManagementTrust.f_CallActor(&CDistributedActorTrustManagerInterface::f_AddUser)(UserID, _UserName);

		auto RegisterResult = co_await fg_LaunchWithStdIn
			(
				_ManagementManagerExe + CFile::mc_ExecutableExtension
				, {"--trust-user-add-authentication-factor", "--authentication-factor", "Password", UserID}
				, _ManagementManagerDirectory
				, {_Password, _Password}
				, _Timeout
			)
		;

		CStr ExportedUser = co_await fg_ExportUser(_ManagementTrust, UserID, false);

		for (auto &SecretsManagerTrust : _SecretsManagerTrusts)
			co_await fg_ImportUser(SecretsManagerTrust, ExportedUser);

		co_return UserID;
	}

	struct CCodeSigningManager_Tests : public NMib::NTest::CTest
	{
		void f_DoTests();
	};

	void CCodeSigningManager_Tests::f_DoTests()
	{
		DMibTestSuite("File Transfer Through Link") -> TCFuture<void>
		{
			CStr RootDirectory = CFile::fs_GetProgramDirectory() / "CodeSigningManagerLinkTests";
			if (CFile::fs_FileExists(RootDirectory))
				CFile::fs_DeleteDirectoryRecursive(RootDirectory);

			CFile::fs_CreateDirectory(RootDirectory);
			fg_TestAddCleanupPath(RootDirectory);

			CStr OutsidePath = RootDirectory / "Outside";
			CFile::fs_CreateDirectory(OutsidePath);

			auto fReceive = [&](CStr const &_LinkPath, CStr const &_FilePath)
				{
					return fg_CallSafe
						(
							[LinkPath = _LinkPath, FilePath = _FilePath, OutsidePath, ReceivePath = RootDirectory / "Receive"]() -> TCFuture<CFileTransferResult>
							{
								TCActor<CFileTransferReceive> Receive = fg_ConstructActor<CFileTransferReceive>(ReceivePath);
								auto DestroyReceive = co_await fg_AsyncDestroy(Receive);

								auto FilesGenerator = fg_CallSafe
									(
										[LinkPath, FilePath, OutsidePath]() -> TCAsyncGenerator<CFileTransferSendDownloadFile>
										{
											CFileTransferSendDownloadFile Link;
											Link.m_FilePath = LinkPath;
											Link.m_FileAttributes = EFileAttrib_Link | EFileAttrib_Directory;
											Link.m_WriteTime = NTime::CTime::fs_NowUTC();
											Link.m_SymlinkContents = OutsidePath;
											co_yield fg_Move(Link);

											CFileTransferSendDownloadFile Directory;
											Directory.m_FilePath = FilePath;
											Directory.m_FileAttributes = EFileAttrib_Directory;
											Directory.m_WriteTime = NTime::CTime::fs_NowUTC();
											co_yield fg_Move(Directory);

											co_return {};
										}
									)
								;

								co_return co_await Receive
									(
										&CFileTransferReceive::f_ReceiveFiles
										, fg_Move(FilesGenerator)
										, gc_IdealNetworkQueueSize
										, CFileTransferReceive::EReceiveFlag_DeleteExisting
									)
								;
							}
						)
					;
				}
			;

			auto BelowLink = co_await fReceive("Link", "Link/New").f_Wrap();
			DMibAssertTrue(!BelowLink);
			DMibExpect(BelowLink.f_GetExceptionStr().f_Find("through link 'Link'"), >=, 0);

			auto SamePath = co_await fReceive("Link2", "Link2").f_Wrap();
			DMibAssertTrue(!SamePath);
			DMibExpect(SamePath.f_GetExceptionStr().f_Find("through link 'Link2'"), >=, 0);

			auto RootLink = co_await fReceive("", "New").f_Wrap();
			DMibAssertTrue(!RootLink);
			DMibExpect(RootLink.f_GetExceptionStr().f_Find("An incoming link cannot replace the transfer root"), >=, 0);

			DMibExpectFalse(CFile::fs_FileExists(OutsidePath / "New"));

			co_return {};
		};

		DMibTestSuite("General") -> TCFuture<void>
		{
			auto CaptureExceptions = co_await g_CaptureExceptions;

			CStr ProgramDirectory = CFile::fs_GetProgramDirectory();
			CStr RootDirectory = ProgramDirectory + "/CodeSigningManagerTests";
			fg_TestAddCleanupPath(RootDirectory);

			bool bEnableLogs = !!(fg_TestReportFlags() & ETestReportFlag_EnableLogs);

			TCVector<CStr> LogParams;
			if (bEnableLogs)
				LogParams = {"--log-to-stderr", "--no-color"};

			CProcessLaunch::fs_KillProcessesInDirectory("*", {}, RootDirectory, 10.0);

			for (umint iAttempt = 0; iAttempt < 5; ++iAttempt)
			{
				try
				{
					if (CFile::fs_FileExists(RootDirectory))
						CFile::fs_DeleteDirectoryRecursive(RootDirectory);
					break;
				}
				catch (NFile::CExceptionFile const &)
				{
				}
			}

			CFile::fs_CreateDirectory(RootDirectory);

			CTrustManagerTestHelper TrustManagerState;
			TCActor<CDistributedActorTrustManager> TrustManager = TrustManagerState.f_TrustManager("TestHelper", {}, true, CActorDistributionCryptographySettings::fs_DefaultKeySetting());
			auto AsyncDestroyTrustManager = co_await fg_AsyncDestroy(TrustManager);

			CStr TestHostID = co_await TrustManager(&CDistributedActorTrustManager::f_GetHostID);
			CTrustedSubscriptionTestHelper Subscriptions{TrustManager};

			CDistributedActorTrustManager_Address ServerAddress;
			ServerAddress.m_URL = "wss://[UNIX(666):{}]/"_f << fg_GetSafeUnixSocketPath("{}/controller.sock"_f << RootDirectory);
			co_await TrustManager(&CDistributedActorTrustManager::f_AddListen, ServerAddress, 0);

			CDistributedApp_LaunchHelperDependencies Dependencies;
			Dependencies.m_Address = ServerAddress.m_URL;
			Dependencies.m_TrustManager = TrustManager;
			Dependencies.m_DistributionManager = co_await TrustManager(&CDistributedActorTrustManager::f_GetDistributionManager);

			NMib::NConcurrency::CDistributedActorSecurity Security;
			Security.m_AllowedIncomingConnectionNamespaces.f_Insert(CSecretsManager::mc_pDefaultNamespace);
			Security.m_AllowedIncomingConnectionNamespaces.f_Insert(CCodeSigningManager::mc_pDefaultNamespace);
			co_await Dependencies.m_DistributionManager(&CActorDistributionManager::f_SetSecurity, Security);

			TCActor<CDistributedApp_LaunchHelper> LaunchHelper = fg_ConstructActor<CDistributedApp_LaunchHelper>(Dependencies, bEnableLogs);
			auto AsyncDestroyLaunchHelper = co_await fg_AsyncDestroy(LaunchHelper);

			CStr KeyManagerDirectory = RootDirectory + "/KeyManager";
			CFile::fs_CreateDirectory(KeyManagerDirectory);
			CFile::fs_DiffCopyFileOrDirectory(ProgramDirectory + "/TestApps/KeyManager", KeyManagerDirectory, nullptr);

			CStr CloudClientDirectory = RootDirectory + "/MalterlibCloud";
			CFile::fs_CreateDirectory(CloudClientDirectory);
			CFile::fs_DiffCopyFileOrDirectory(ProgramDirectory + "/TestApps/MalterlibCloud", CloudClientDirectory, nullptr);

			umint nSecretsManagers = 2;
			TCVector<CStr> SecretsManagerDirectories;
			for (umint iSecretsManager = 0; iSecretsManager < nSecretsManagers; ++iSecretsManager)
			{
				CStr SecretsManagerName = "SecretsManager{sf0,sl2}"_f << iSecretsManager;
				CStr SecretsManagerDirectory = RootDirectory + "/" + SecretsManagerName;
				CFile::fs_CreateDirectory(SecretsManagerDirectory);
				SecretsManagerDirectories.f_InsertLast(SecretsManagerDirectory);
			}

			CStr SigningCodeSigningManagerDirectory = RootDirectory + "/CodeSigningManager_Signing";
			CStr ManagementCodeSigningManagerDirectory = RootDirectory + "/CodeSigningManager_Management";
			CFile::fs_CreateDirectory(SigningCodeSigningManagerDirectory);
			CFile::fs_CreateDirectory(ManagementCodeSigningManagerDirectory);
			CFile::fs_DiffCopyFileOrDirectory(ProgramDirectory + "/TestApps/CodeSigningManager", SigningCodeSigningManagerDirectory, nullptr);
			CFile::fs_DiffCopyFileOrDirectory(ProgramDirectory + "/TestApps/CodeSigningManager", ManagementCodeSigningManagerDirectory, nullptr);

			TCVector<CDistributedApp_LaunchInfo> SecretsManagerLaunches;
			for (umint iSecretsManager = 0; iSecretsManager < nSecretsManagers; ++iSecretsManager)
			{
				CStr SecretsManagerName = "SecretsManager{sf0,sl2}"_f << iSecretsManager;
				auto Launch = co_await LaunchHelper
					(
						&CDistributedApp_LaunchHelper::f_LaunchInProcess
						, SecretsManagerName
						, SecretsManagerDirectories[iSecretsManager]
						, &fg_ConstructApp_SecretsManager
						, TCVector<CStr>{}
					)
				;
				SecretsManagerLaunches.f_Insert(fg_Move(Launch));
			}

			auto KeyManagerLaunch = co_await LaunchHelper(&CDistributedApp_LaunchHelper::f_LaunchInProcess, "KeyManager", KeyManagerDirectory, &fg_ConstructApp_KeyManager, TCVector<CStr>{});
			DMibExpect(KeyManagerLaunch.m_HostID, !=, "");

			auto pKeyManagerTrust = KeyManagerLaunch.m_pTrustInterface;
			auto &KeyManagerTrust = *pKeyManagerTrust;
			CStr KeyManagerHostID = KeyManagerLaunch.m_HostID;

			CDistributedActorTrustManager_Address KeyManagerServerAddress;
			KeyManagerServerAddress.m_URL = "wss://[UNIX(666):{}]/"_f << fg_GetSafeUnixSocketPath("{}/KeyManager.sock"_f << KeyManagerDirectory);
			co_await KeyManagerTrust.f_CallActor(&CDistributedActorTrustManagerInterface::f_AddListen)
				(CDistributedActorTrustManagerInterface::CAddListen{.m_Address = KeyManagerServerAddress})
			;

			{
				TCActor<CProcessLaunchActor> KeyManagerCommandLine = fg_Construct();
				auto AsyncDestroyKM = co_await fg_AsyncDestroy(KeyManagerCommandLine);

				CProcessLaunchActor::CSimpleLaunch LaunchParams
					{
						KeyManagerDirectory + "/KeyManager"
						, {"--provide-password"}
						, KeyManagerDirectory
						, CProcessLaunchActor::ESimpleLaunchFlag_None
					}
				;
				LaunchParams.m_DestructFlags = EProcessLaunchCloseFlag_BlockOnExit;
				LaunchParams.m_ToLog = CProcessLaunchActor::ELogFlag_All;
				if (fg_TestReportFlags() & ETestReportFlag_EnableLogs)
					LaunchParams.m_ToLog |= CProcessLaunchActor::ELogFlag_AdditionallyOutputToStdErr;

				TCPromise<void> LaunchedPromise;
				TCPromise<void> ExitedPromise;

				LaunchParams.m_Params.m_fOnStateChange = [LaunchedPromise, ExitedPromise](CProcessLaunchStateChangeVariant const &_State, fp64 _TimeSinceStart)
					{
						switch (_State.f_GetTypeID())
						{
						case EProcessLaunchState_Launched: LaunchedPromise.f_SetResult(); break;
						case EProcessLaunchState_LaunchFailed: LaunchedPromise.f_SetException(DMibErrorInstance(_State.f_Get<EProcessLaunchState_LaunchFailed>())); break;
						case EProcessLaunchState_Exited:
							{
								auto ExitStatus = _State.f_Get<EProcessLaunchState_Exited>();
								if (ExitStatus)
									ExitedPromise.f_SetException(DMibErrorInstance(fg_Format("KeyManager password setup exited with status {}", ExitStatus)));
								else
									ExitedPromise.f_SetResult();
							}
							break;
						}
					}
				;
				auto LaunchSubscription = co_await KeyManagerCommandLine(&CProcessLaunchActor::f_Launch, fg_Move(LaunchParams), fg_CurrentActor());
				co_await LaunchedPromise.f_MoveFuture().f_Timeout(gs_Timeout, "Timed out starting KeyManager");
				co_await KeyManagerCommandLine(&CProcessLaunchActor::f_SendStdIn, "Password\n");
				co_await ExitedPromise.f_MoveFuture().f_Timeout(gs_Timeout, "Timed out setting the KeyManager password");
			}

			auto SigningCodeSigningManagerLaunch = co_await LaunchHelper
				(
					&CDistributedApp_LaunchHelper::f_LaunchInProcess
					, "CodeSigningManager_Signing"
					, SigningCodeSigningManagerDirectory
					, &fg_ConstructApp_CodeSigningManager
					, TCVector<CStr>{}
				)
			;
			DMibExpect(SigningCodeSigningManagerLaunch.m_HostID, !=, "");

			auto ManagementCodeSigningManagerLaunch = co_await LaunchHelper
				(
					&CDistributedApp_LaunchHelper::f_LaunchInProcess
					, "CodeSigningManager_Management"
					, ManagementCodeSigningManagerDirectory
					, &fg_ConstructApp_CodeSigningManager
					, TCVector<CStr>{}
				)
			;
			DMibExpect(ManagementCodeSigningManagerLaunch.m_HostID, !=, "");

			static auto constexpr c_WaitForSubscriptions = EDistributedActorTrustManagerOrderingFlag_WaitForSubscriptions;

			auto fPermissionsAdd = [](auto &&_HostID, auto &&_Permissions, CStr const &_UserID = "")
				{
					return CDistributedActorTrustManagerInterface::CAddPermissions{{_HostID, _UserID}, _Permissions, c_WaitForSubscriptions};
				}
			;

			auto fNamespaceHosts = [](auto &&_Namespace, auto &&_Hosts)
				{
					return CDistributedActorTrustManagerInterface::CChangeNamespaceHosts{_Namespace, _Hosts, c_WaitForSubscriptions};
				}
			;

			TCSet<CStr> AllSecretsManagerHosts;
			TCMap<CStr, TCSharedPointer<TCDistributedActorInterfaceWithID<CDistributedActorTrustManagerInterface>>> AllSecretsManagerTrust;
			TCMap<CStr, CDistributedActorTrustManager_Address> AllSecretsManagerAddresses;

			{
				TCFutureVector<void> ListenResults;
				umint iSecretsManager = 0;
				for (auto &SecretsManager : SecretsManagerLaunches)
				{
					AllSecretsManagerHosts[SecretsManager.m_HostID];
					AllSecretsManagerTrust[SecretsManager.m_HostID] = SecretsManager.m_pTrustInterface;

					CDistributedActorTrustManager_Address Address;
					Address.m_URL = "wss://[UNIX(666):{}]/"_f << fg_GetSafeUnixSocketPath("{}/SecretsManager.sock"_f << SecretsManagerDirectories[iSecretsManager]);
					AllSecretsManagerAddresses[SecretsManager.m_HostID] = Address;

					SecretsManager.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddListen)
						(CDistributedActorTrustManagerInterface::CAddListen{.m_Address = Address})
						> ListenResults
					;
					++iSecretsManager;
				}
				fg_CombineResults(co_await fg_AllDoneWrapped(ListenResults));
			}

			CDistributedActorTrustManager_Address SigningCodeSigningManagerAddress;
			SigningCodeSigningManagerAddress.m_URL = "wss://[UNIX(666):{}]/"_f << fg_GetSafeUnixSocketPath("{}/CodeSigningManager.sock"_f << SigningCodeSigningManagerDirectory);
			co_await SigningCodeSigningManagerLaunch.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddListen)
				(CDistributedActorTrustManagerInterface::CAddListen{.m_Address = SigningCodeSigningManagerAddress})
			;

			CDistributedActorTrustManager_Address ManagementCodeSigningManagerAddress;
			ManagementCodeSigningManagerAddress.m_URL = "wss://[UNIX(666):{}]/"_f << fg_GetSafeUnixSocketPath("{}/CodeSigningManager.sock"_f << ManagementCodeSigningManagerDirectory);
			co_await ManagementCodeSigningManagerLaunch.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddListen)
				(CDistributedActorTrustManagerInterface::CAddListen{.m_Address = ManagementCodeSigningManagerAddress})
			;

			CStr SigningHostID = SigningCodeSigningManagerLaunch.m_HostID;
			CStr ManagementHostID = ManagementCodeSigningManagerLaunch.m_HostID;

			co_await TrustManager
				(
					&CDistributedActorTrustManager::f_AllowHostsForNamespace
					, CCodeSigningManager::mc_pDefaultNamespace
					, fg_CreateSet<CStr>(SigningHostID, ManagementHostID)
					, EDistributedActorTrustManagerOrderingFlag_WaitForSubscriptions
				)
			;

			co_await SigningCodeSigningManagerLaunch.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)
				(fPermissionsAdd(TestHostID, TCMap<CStr, CPermissionRequirements>{{"CodeSigningManager/Command/SignFiles", {}}, {"CodeSigningManager/SignAll", {}}}))
			;

			{
				TCFutureVector<void> SetupResults;

				for (auto &SecretsManagerHost : AllSecretsManagerHosts)
				{
					auto pSecretsManagerTrust = AllSecretsManagerTrust[SecretsManagerHost];
					auto &SecretsManagerTrust = *pSecretsManagerTrust;

					SecretsManagerTrust.f_CallActor(&CDistributedActorTrustManagerInterface::f_AllowHostsForNamespace)
						(fNamespaceHosts(CKeyManager::mc_pDefaultNamespace, fg_CreateSet<CStr>(KeyManagerHostID)))
						> SetupResults
					;

					TCPromise<void> Promise;
					KeyManagerTrust.f_CallActor(&CDistributedActorTrustManagerInterface::f_GenerateConnectionTicket)
						(CDistributedActorTrustManagerInterface::CGenerateConnectionTicket{KeyManagerServerAddress})
						> Promise / [=](CDistributedActorTrustManagerInterface::CTrustGenerateConnectionTicketResult &&_Ticket)
						{
							auto &SecretsManagerTrust = *pSecretsManagerTrust;
							SecretsManagerTrust.f_CallActor(&CDistributedActorTrustManagerInterface::f_AddClientConnection)
								(CDistributedActorTrustManagerInterface::CAddClientConnection{.m_TrustTicket = _Ticket.m_Ticket, .m_Timeout = gs_Timeout})
								> Promise.f_ReceiveAny()
							;
						}
					;
					Promise.f_MoveFuture() > SetupResults;

					SecretsManagerTrust.f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)
						(
							fPermissionsAdd
							(
								KeyManagerHostID
								, TCMap<CStr, CPermissionRequirements>
								{
									{"SecretsManager/CommandAll", {}}
								}
							)
						)
						> SetupResults
					;
				}

				fg_CombineResults(co_await fg_AllDoneWrapped(SetupResults));
			}

			CStr AuthorityPassword = "AuthorityPassword123";
			CStr SigningCertPassword = "SigningCertPassword123";
			CStr ManagementManagerExe = ManagementCodeSigningManagerDirectory + "/CodeSigningManager";

			TCVector<TCDistributedActor<CDistributedActorTrustManagerInterface>> SecretsManagerTrusts;
			for (auto &SecretsManager : SecretsManagerLaunches)
				SecretsManagerTrusts.f_InsertLast(SecretsManager.m_pTrustInterface->f_GetActor());

			CStr AuthorityUserID = co_await fg_CreateAndImportUser
				(
					ManagementManagerExe
					, ManagementCodeSigningManagerDirectory
					, ManagementCodeSigningManagerLaunch.m_pTrustInterface->f_GetActor()
					, SecretsManagerTrusts
					, "AuthorityManager"
					, AuthorityPassword
					, gs_Timeout
				)
			;

			CStr SigningCertUserID = co_await fg_CreateAndImportUser
				(
					ManagementManagerExe
					, ManagementCodeSigningManagerDirectory
					, ManagementCodeSigningManagerLaunch.m_pTrustInterface->f_GetActor()
					, SecretsManagerTrusts
					, "SigningCertManager"
					, SigningCertPassword
					, gs_Timeout
				)
			;

			{
				TCFutureVector<void> SetupResults;

				for (auto &SecretsManagerHost : AllSecretsManagerHosts)
				{
					auto pSecretsManagerTrust = AllSecretsManagerTrust[SecretsManagerHost];
					auto &SecretsManagerTrust = *pSecretsManagerTrust;
					auto Address = AllSecretsManagerAddresses[SecretsManagerHost];

					{
						TCPromise<void> Promise;
						SecretsManagerTrust.f_CallActor(&CDistributedActorTrustManagerInterface::f_GenerateConnectionTicket)
							(CDistributedActorTrustManagerInterface::CGenerateConnectionTicket{Address})
							> Promise / [=, pTrust = SigningCodeSigningManagerLaunch.m_pTrustInterface]
							(CDistributedActorTrustManagerInterface::CTrustGenerateConnectionTicketResult &&_Ticket)
							{
								pTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddClientConnection)
									(CDistributedActorTrustManagerInterface::CAddClientConnection{.m_TrustTicket = _Ticket.m_Ticket, .m_Timeout = gs_Timeout})
									> Promise.f_ReceiveAny()
								;
							}
						;
						Promise.f_MoveFuture() > SetupResults;
					}

					{
						TCPromise<void> Promise;
						SecretsManagerTrust.f_CallActor(&CDistributedActorTrustManagerInterface::f_GenerateConnectionTicket)
							(CDistributedActorTrustManagerInterface::CGenerateConnectionTicket{Address})
							> Promise / [=, pTrust = ManagementCodeSigningManagerLaunch.m_pTrustInterface]
							(CDistributedActorTrustManagerInterface::CTrustGenerateConnectionTicketResult &&_Ticket)
							{
								pTrust->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddClientConnection)
									(CDistributedActorTrustManagerInterface::CAddClientConnection{.m_TrustTicket = _Ticket.m_Ticket, .m_Timeout = gs_Timeout})
									> Promise.f_ReceiveAny()
								;
							}
						;
						Promise.f_MoveFuture() > SetupResults;
					}

					SigningCodeSigningManagerLaunch.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AllowHostsForNamespace)
						(fNamespaceHosts(CSecretsManager::mc_pDefaultNamespace, fg_CreateSet<CStr>(SecretsManagerHost)))
						> SetupResults
					;

					ManagementCodeSigningManagerLaunch.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AllowHostsForNamespace)
						(fNamespaceHosts(CSecretsManager::mc_pDefaultNamespace, fg_CreateSet<CStr>(SecretsManagerHost)))
						> SetupResults
					;

					ManagementCodeSigningManagerLaunch.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AllowHostsForNamespace)
						(fNamespaceHosts(ICDistributedActorAuthentication::mc_pDefaultNamespace, fg_CreateSet<CStr>(SecretsManagerHost)))
						> SetupResults
					;

					TCMap<CStr, CPermissionRequirements> CommonPermissions =
						{
							{"SecretsManager/Command/SubscribeToChanges", {}}
							, {"SecretsManager/Command/GetSecretProperties", {}}
							, {"SecretsManager/Command/GetSecret", {}}
						}
					;

					TCMap<CStr, CPermissionRequirements> SigningManagerPermissions = CommonPermissions;
					SigningManagerPermissions["SecretsManager/Read/SemanticID/org.malterlib.codesign.authority#*/Tag/Public"] = {};
					SigningManagerPermissions["SecretsManager/Read/SemanticID/org.malterlib.codesign.signingcert#*/Tag/Public"] = {};
					SigningManagerPermissions["SecretsManager/Read/SemanticID/org.malterlib.codesign.signingcert#*/Tag/Private"] = {};

					SecretsManagerTrust.f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)(fPermissionsAdd(SigningHostID, SigningManagerPermissions)) > SetupResults;

					TCMap<CStr, CPermissionRequirements> ManagementManagerCommonPermissions = CommonPermissions;
					ManagementManagerCommonPermissions["SecretsManager/Read/SemanticID/org.malterlib.codesign.authority#*/Tag/Public"] = {};
					ManagementManagerCommonPermissions["SecretsManager/Read/SemanticID/org.malterlib.codesign.signingcert#*/Tag/Public"] = {};

					SecretsManagerTrust.f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)(fPermissionsAdd(ManagementHostID, ManagementManagerCommonPermissions))
						> SetupResults
					;

					CPermissionRequirements PasswordAuth;
					PasswordAuth.m_AuthenticationFactors.f_Insert(fg_CreateSet<CStr>("Password"));

					TCMap<CStr, CPermissionRequirements> AuthorityUserPermissions;
					AuthorityUserPermissions["SecretsManager/Read/SemanticID/org.malterlib.codesign.authority#*/Tag/Private"] = PasswordAuth;
					AuthorityUserPermissions["SecretsManager/Write/SemanticID/org.malterlib.codesign.authority#*/Tag/Private"] = PasswordAuth;
					AuthorityUserPermissions["SecretsManager/Write/SemanticID/org.malterlib.codesign.authority#*/Tag/Public"] = PasswordAuth;
					AuthorityUserPermissions["SecretsManager/Command/SetSecretProperties"] = PasswordAuth;

					SecretsManagerTrust.f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)(fPermissionsAdd(ManagementHostID, AuthorityUserPermissions, AuthorityUserID))
						> SetupResults
					;

					TCMap<CStr, CPermissionRequirements> SigningCertUserPermissions;
					SigningCertUserPermissions["SecretsManager/Read/SemanticID/org.malterlib.codesign.authority#*/Tag/Private"] = PasswordAuth;
					SigningCertUserPermissions["SecretsManager/Read/SemanticID/org.malterlib.codesign.signingcert#*/Tag/Private"] = PasswordAuth;
					SigningCertUserPermissions["SecretsManager/Write/SemanticID/org.malterlib.codesign.signingcert#*/Tag/Private"] = PasswordAuth;
					SigningCertUserPermissions["SecretsManager/Write/SemanticID/org.malterlib.codesign.signingcert#*/Tag/Public"] = PasswordAuth;
					SigningCertUserPermissions["SecretsManager/Command/SetSecretProperties"] = PasswordAuth;

					SecretsManagerTrust.f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)
						(fPermissionsAdd(ManagementHostID, SigningCertUserPermissions, SigningCertUserID))
						> SetupResults
					;
				}

				fg_CombineResults(co_await fg_AllDoneWrapped(SetupResults));
			}

			CStr TestFilePath = RootDirectory + "/TestFile.txt";
			CFile::fs_WriteStringToFile(TestFilePath, "This is a test file for code signing.\nIt has multiple lines.\n");

			CStr AuthorityName = "TestAuthority";
			CStr SigningCertName = "TestSigningCert";

			auto fGetParams = [&](TCVector<CStr> const &_Params)
				{
					TCVector<CStr> Params = _Params;
					Params.f_Insert(LogParams);
					return Params;
				}
			;

			for (auto const &KeyParams : TCVector<TCVector<CStr>>{{"--elliptic-curve-type", "secp256r1"}, {"--rsa-size", "2048"}})
			{
				DMibTestPath("Create Authority with Weak Key {}"_f << KeyParams[1]);

				TCVector<CStr> Params{"--authority-create", "--name", "WeakKeyAuthority"};
				Params.f_Insert(KeyParams);
				auto WeakKeyResult = co_await CProcessLaunchActor::fs_LaunchSimple
					(
						CProcessLaunchActor::CSimpleLaunch
						{
							ManagementCodeSigningManagerDirectory + "/CodeSigningManager" + CFile::mc_ExecutableExtension
							, fGetParams(Params)
							, ManagementCodeSigningManagerDirectory
							, CProcessLaunchActor::ESimpleLaunchFlag_None
						}
					)
					.f_Wrap()
				;
				DMibAssertNoException(WeakKeyResult.f_Access());
				DMibExpect(WeakKeyResult->m_ExitCode, !=, 0);
				CStr Output = WeakKeyResult->f_GetStdOut() + WeakKeyResult->f_GetErrorOut();
				DMibExpect(Output.f_Find(KeyParams[0] == "--rsa-size" ? "at least 3072 bits" : "secp384r1"), >=, 0)(ETestFlag_Aggregated);
			}

			{
				DMibTestPath("Create Authority and SigningCert via Management Manager");

				CStr AuthLifetimeMinutes = "{}"_f << fg_Max((gs_Timeout / 60.0).f_ToIntRound(), 1);

				auto AuthorityResult = co_await fg_LaunchWithStdIn
					(
						ManagementCodeSigningManagerDirectory + "/CodeSigningManager" + CFile::mc_ExecutableExtension
						,
						{
							"--authority-create"
							, "--name"
							, AuthorityName
							, "--elliptic-curve-type"
							, "secp521r1"
							, "--authentication-user"
							, AuthorityUserID
							, "--authentication-lifetime"
							, AuthLifetimeMinutes
						}
						, ManagementCodeSigningManagerDirectory
						, {AuthorityPassword, AuthorityPassword, AuthorityPassword, AuthorityPassword}
						, gs_Timeout
					)
					.f_Wrap()
				;
				DMibAssertNoException(AuthorityResult.f_Access());

				auto SigningCertResult = co_await fg_LaunchWithStdIn
					(
						ManagementCodeSigningManagerDirectory + "/CodeSigningManager" + CFile::mc_ExecutableExtension
						,
						{
							"--signing-cert-create"
							, "--signing-cert"
							, SigningCertName
							, "--authority"
							, AuthorityName
							, "--elliptic-curve-type"
							, "secp521r1"
							, "--authentication-user"
							, SigningCertUserID
							, "--authentication-lifetime"
							, AuthLifetimeMinutes
						}
						, ManagementCodeSigningManagerDirectory
						,
						{
							SigningCertPassword
							, SigningCertPassword
							, SigningCertPassword
							, SigningCertPassword
							, SigningCertPassword
						}
						, gs_Timeout
					)
					.f_Wrap()
				;
				DMibAssertNoException(SigningCertResult.f_Access());
			}

			auto AuthorityInfoResult = co_await CProcessLaunchActor::fs_LaunchSimple
				(
					CProcessLaunchActor::CSimpleLaunch
					{
						ManagementCodeSigningManagerDirectory + "/CodeSigningManager" + CFile::mc_ExecutableExtension
						, fGetParams({"--authority-info", "--name", AuthorityName})
						, ManagementCodeSigningManagerDirectory
						, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
					}
				)
				.f_Wrap()
			;
			DMibAssertNoException(AuthorityInfoResult.f_Access());

			CEJsonSorted AuthorityInfo = CEJsonSorted::fs_FromString(AuthorityInfoResult->f_GetStdOut());
			CByteVector AuthorityCertificate = AuthorityInfo["Certificate"].f_Binary();
			CVerifyOptions const VerifyOptions
				{
					.m_Flags = EVerifyFlag::mc_Default | EVerifyFlag::mc_RequireKeyUsage
					, .m_PostQuantumTrustedCACertificates = {AuthorityInfo["PostQuantumCertificate"].f_Binary()}
					, .m_AllowedKeyTypes = {CPublicKeySettings_EC_Secp521r1{}}
				}
			;
			DMibExpectTrue(AuthorityCertificate.f_GetLen() > 0);

			auto CodeSigningManagerActor = co_await Subscriptions.f_SubscribeFromHostAsync<CCodeSigningManager>(SigningHostID);

			{
				DMibTestPath("Sign File via Direct Interface");

				auto SignatureJson = co_await fg_SignFilesViaInterface(CodeSigningManagerActor, TestFilePath, AuthorityName, SigningCertName, gc_IdealNetworkQueueSize, gs_Timeout);

				DMibExpectTrue(SignatureJson.f_GetMember("DigestAlgorithm") != nullptr);
				DMibExpectTrue(SignatureJson.f_GetMember("InputType") != nullptr);
				DMibExpectTrue(SignatureJson.f_GetMember("Manifest") != nullptr);
				DMibExpectTrue(SignatureJson.f_GetMember("Signature") != nullptr);
				DMibExpectTrue(SignatureJson.f_GetMember("Certificate") != nullptr);

				TCVector<CByteVector> TrustedCAs;
				TrustedCAs.f_InsertLast(AuthorityCertificate);

				auto fVerifyFiles = fg_VerifyFiles(fg_TempCopy(TestFilePath), fg_TempCopy(SignatureJson), fg_TempCopy(TrustedCAs), fg_TempCopy(VerifyOptions));
				auto VerifyResult = co_await fVerifyFiles().f_Wrap();
				DMibExpectTrue(VerifyResult);
			}

			{
				CStr CloudClientExe = CloudClientDirectory + "/MalterlibCloud";
				auto CloudClientHostIDResult = co_await CProcessLaunchActor::fs_LaunchSimple
					(
						CProcessLaunchActor::CSimpleLaunch
						{
							CloudClientExe + CFile::mc_ExecutableExtension
							, fGetParams({"--trust-host-id"})
							, CloudClientDirectory
							, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
						}
					)
				;
				CStr CloudClientHostID = CloudClientHostIDResult.f_GetStdOut().f_Trim();

				auto Ticket = co_await SigningCodeSigningManagerLaunch.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_GenerateConnectionTicket)
					(CDistributedActorTrustManagerInterface::CGenerateConnectionTicket{SigningCodeSigningManagerAddress})
				;

				co_await CProcessLaunchActor::fs_LaunchSimple
					(
						CProcessLaunchActor::CSimpleLaunch
						{
							CloudClientExe + CFile::mc_ExecutableExtension
							, fGetParams
							(
								{
									"--trust-connection-add"
									, "--trusted-namespaces"
									, _[CCodeSigningManager::mc_pDefaultNamespace].f_ToString(nullptr)
									, Ticket.m_Ticket.f_ToStringTicket()
								}
							)
							, CloudClientDirectory
							, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
						}
					)
				;

				co_await SigningCodeSigningManagerLaunch.m_pTrustInterface->f_CallActor(&CDistributedActorTrustManagerInterface::f_AddPermissions)
					(
						fPermissionsAdd
						(
							CloudClientHostID
							, TCMap<CStr, CPermissionRequirements>
							{
								{"CodeSigningManager/Command/SignFiles", {}}
								, {fg_Format("CodeSigningManager/Sign/{}/{}", AuthorityName, SigningCertName), {}}
							}
						)
					)
				;
			}

			{
				DMibTestPath("Sign File via MalterlibCloud CLI (stdout)");

				auto Result = co_await CProcessLaunchActor::fs_LaunchSimple
					(
						CProcessLaunchActor::CSimpleLaunch
						{
							CloudClientDirectory + "/MalterlibCloud" + CFile::mc_ExecutableExtension
							, fGetParams({"--code-signing-manager-sign-files", "--input", TestFilePath, "--authority", AuthorityName, "--signing-cert", SigningCertName, "--stdout"})
							, CloudClientDirectory
							, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
						}
					)
					.f_Wrap()
				;

				DMibAssertNoException(Result.f_Access());

				CEJsonSorted SignatureJson = CEJsonSorted::fs_FromString(Result->f_GetStdOut());

				DMibExpectTrue(SignatureJson.f_GetMember("DigestAlgorithm") != nullptr);
				DMibExpectTrue(SignatureJson.f_GetMember("InputType") != nullptr);
				DMibExpectTrue(SignatureJson.f_GetMember("Manifest") != nullptr);
				DMibExpectTrue(SignatureJson.f_GetMember("Signature") != nullptr);
				DMibExpectTrue(SignatureJson.f_GetMember("Certificate") != nullptr);
			}

#ifndef DPlatformFamily_Windows
			{
				DMibTestPath("Sign Directory with Unlistable Subdirectory via MalterlibCloud CLI");

				CStr DirectoryPath = RootDirectory + "/Unlistable";
				CStr UnlistablePath = DirectoryPath + "/Directory";
				CFile::fs_CreateDirectory(UnlistablePath);
				CFile::fs_WriteStringToFile(UnlistablePath + "/File.txt", "Test");
				CFile::fs_SetAttributes(UnlistablePath, EFileAttrib_UnixAttributesValid);
				auto RestoreAttributes = g_OnScopeExit / [&]
					{
						CFile::fs_SetAttributes(UnlistablePath, EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute);
					}
				;

				bool bCanListAnyway = !CFile::fs_FindFiles(UnlistablePath + "/*").f_IsEmpty(); // A privileged process may still be able to list the directory.
				if (!bCanListAnyway)
				{
					auto Result = co_await CProcessLaunchActor::fs_LaunchSimple
						(
							CProcessLaunchActor::CSimpleLaunch
							{
								CloudClientDirectory + "/MalterlibCloud" + CFile::mc_ExecutableExtension
								, fGetParams({"--code-signing-manager-sign-files", "--input", DirectoryPath, "--authority", AuthorityName, "--signing-cert", SigningCertName})
								, CloudClientDirectory
								, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
							}
						)
						.f_Wrap()
					;

					DMibExpectTrue(!Result);
					DMibExpectFalse(CFile::fs_FileExists(DirectoryPath + ".signature.json"));
				}
			}
#endif

			{
				DMibTestPath("Sign File via MalterlibCloud CLI (default output)");

				CStr ExpectedOutputPath = TestFilePath + ".signature.json";

				if (CFile::fs_FileExists(ExpectedOutputPath))
					CFile::fs_DeleteFile(ExpectedOutputPath);

				auto Result = co_await CProcessLaunchActor::fs_LaunchSimple
					(
						CProcessLaunchActor::CSimpleLaunch
						{
							CloudClientDirectory + "/MalterlibCloud" + CFile::mc_ExecutableExtension
							, fGetParams({"--code-signing-manager-sign-files", "--input", TestFilePath, "--authority", AuthorityName, "--signing-cert", SigningCertName})
							, CloudClientDirectory
							, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
						}
					)
					.f_Wrap()
				;

				DMibAssertNoException(Result.f_Access());

				DMibExpectTrue(CFile::fs_FileExists(ExpectedOutputPath));
				DMibExpect(CFile::fs_ReadFile(ExpectedOutputPath)[0], ==, uint8('{')); // fs_ReadStringFromFile strips a UTF-8 BOM, which some JSON parsers reject.

				CStr SignatureStr = CFile::fs_ReadStringFromFile(ExpectedOutputPath);
				CEJsonSorted SignatureJson = CEJsonSorted::fs_FromString(SignatureStr);

				DMibExpectTrue(SignatureJson.f_GetMember("DigestAlgorithm") != nullptr);
				DMibExpectTrue(SignatureJson.f_GetMember("InputType") != nullptr);
				DMibExpectTrue(SignatureJson.f_GetMember("Manifest") != nullptr);
				DMibExpectTrue(SignatureJson.f_GetMember("Signature") != nullptr);
				DMibExpectTrue(SignatureJson.f_GetMember("Certificate") != nullptr);

				TCVector<CByteVector> TrustedCAs;
				TrustedCAs.f_InsertLast(AuthorityCertificate);

				auto fVerifyFiles = fg_VerifyFiles(fg_TempCopy(TestFilePath), fg_TempCopy(SignatureJson), fg_TempCopy(TrustedCAs), fg_TempCopy(VerifyOptions));
				auto VerifyResult = co_await fVerifyFiles().f_Wrap();
				DMibExpectTrue(VerifyResult);

				CFile::fs_DeleteFile(ExpectedOutputPath);
			}

			{
				DMibTestPath("Sign File via MalterlibCloud CLI (custom output)");

				CStr CustomOutputPath = RootDirectory + "/CustomSignature.json";

				if (CFile::fs_FileExists(CustomOutputPath))
					CFile::fs_DeleteFile(CustomOutputPath);

				auto Result = co_await CProcessLaunchActor::fs_LaunchSimple
					(
						CProcessLaunchActor::CSimpleLaunch
						{
							CloudClientDirectory + "/MalterlibCloud" + CFile::mc_ExecutableExtension
							, fGetParams
							(
								{
									"--code-signing-manager-sign-files"
									, "--input"
									, TestFilePath
									, "--authority"
									, AuthorityName
									, "--signing-cert"
									, SigningCertName
									, "--output"
									, CustomOutputPath
								}
							)
							, CloudClientDirectory
							, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
						}
					)
					.f_Wrap()
				;

				DMibAssertNoException(Result.f_Access());

				DMibExpectTrue(CFile::fs_FileExists(CustomOutputPath));

				CStr DefaultOutputPath = TestFilePath + ".signature.json";
				DMibExpectFalse(CFile::fs_FileExists(DefaultOutputPath));

				CStr SignatureStr = CFile::fs_ReadStringFromFile(CustomOutputPath);
				CEJsonSorted SignatureJson = CEJsonSorted::fs_FromString(SignatureStr);

				DMibExpectTrue(SignatureJson.f_GetMember("DigestAlgorithm") != nullptr);
				DMibExpectTrue(SignatureJson.f_GetMember("Signature") != nullptr);

				TCVector<CByteVector> TrustedCAs;
				TrustedCAs.f_InsertLast(AuthorityCertificate);

				auto fVerifyFiles = fg_VerifyFiles(fg_TempCopy(TestFilePath), fg_TempCopy(SignatureJson), fg_TempCopy(TrustedCAs), fg_TempCopy(VerifyOptions));
				auto VerifyResult = co_await fVerifyFiles().f_Wrap();
				DMibExpectTrue(VerifyResult);
			}

			{
				DMibTestPath("Secrets Manager That Missed a Reissue");

				auto fRunManagement = [&](TCVector<CStr> const &_Params)
					{
						TCVector<CStr> Params = _Params;
						Params.f_Insert({"--authentication-user", SigningCertUserID, "--authentication-lifetime", "{}"_f << fg_Max((gs_Timeout / 60.0).f_ToIntRound(), 1)});

						return fg_LaunchWithStdIn
							(
								ManagementCodeSigningManagerDirectory + "/CodeSigningManager" + CFile::mc_ExecutableExtension
								, Params
								, ManagementCodeSigningManagerDirectory
								,
								{ // Allow for a key read and two record writes per secrets manager.
									SigningCertPassword
									, SigningCertPassword
									, SigningCertPassword
									, SigningCertPassword
									, SigningCertPassword
									, SigningCertPassword
								}
								, gs_Timeout
								, true
							)
						;
					}
				;

				auto UnknownResult = co_await fRunManagement({"--signing-cert-resync", "--signing-cert", "Unknown"}).f_Wrap();
				DMibExpectTrue(!UnknownResult);

				co_await SecretsManagerLaunches[0].f_Destroy();

				// The certificate expires 3,650 days after issuance, within the 4,000-day reissue window.
				CStr ReissueOutput = co_await fRunManagement({"--signing-cert-reissue-certificate", "--days", "4000"});
				DMibExpect(ReissueOutput.f_Find("Updated the private key record"), >=, 0);

				// Manager 0 missed the reissue and still holds the previous signing keys.
				SecretsManagerLaunches[0] = co_await LaunchHelper
					(
						&CDistributedApp_LaunchHelper::f_LaunchInProcess
						, "SecretsManager00"
						, SecretsManagerDirectories[0]
						, &fg_ConstructApp_SecretsManager
						, TCVector<CStr>{}
					)
				;

				auto fSignAndVerify = [&]
					{
						return fg_CallSafe
							(
								[CodeSigningManagerActor, TestFilePath, AuthorityName, SigningCertName, AuthorityCertificate, VerifyOptions]() -> TCFuture<void>
								{
									auto SignatureJson = co_await fg_SignFilesViaInterface
										(
											CodeSigningManagerActor
											, TestFilePath
											, AuthorityName
											, SigningCertName
											, gc_IdealNetworkQueueSize
											, gs_Timeout
										)
									;
									auto fVerifyFiles = fg_VerifyFiles(fg_TempCopy(TestFilePath), fg_Move(SignatureJson), {AuthorityCertificate}, fg_TempCopy(VerifyOptions));
									co_await fVerifyFiles();

									co_return {};
								}
							)
						;
					}
				;

				{
					DMibTestPath("Only the Previous Version Available");

					co_await SecretsManagerLaunches[1].f_Destroy();

					bool bSigned = false;
					for (umint iAttempt = 0; iAttempt < 60 && !bSigned; ++iAttempt)
					{
						bSigned = !!co_await fSignAndVerify().f_Wrap();
						if (!bSigned)
							co_await fg_Timeout(0.5);
					}
					DMibExpectTrue(bSigned);

					SecretsManagerLaunches[1] = co_await LaunchHelper
						(
							&CDistributedApp_LaunchHelper::f_LaunchInProcess
							, "SecretsManager01"
							, SecretsManagerDirectories[1]
							, &fg_ConstructApp_SecretsManager
							, TCVector<CStr>{}
						)
					;
				}

				bool bResynced = false;
				for (umint iAttempt = 0; iAttempt < 60 && !bResynced; ++iAttempt)
				{
					auto ResyncOutput = co_await fRunManagement({"--signing-cert-resync"}).f_Wrap();
					bResynced = ResyncOutput && ResyncOutput->f_Find("Updated the private key record") >= 0;

					auto SignResult = co_await fSignAndVerify().f_Wrap();
					DMibTestPath("Attempt {}"_f << iAttempt);
					DMibExpectNoException(SignResult.f_Access());

					if (!bResynced)
						co_await fg_Timeout(0.5);
				}
				DMibExpectTrue(bResynced);

				auto SignResult = co_await fSignAndVerify().f_Wrap();
				DMibExpectNoException(SignResult.f_Access());
			}

			{
				DMibTestPath("Detached Signature via MalterlibCloud CLI");

				auto fSignDetached = [&](CStr const &_Input, TCVector<CStr> const &_ExtraParams) -> CProcessLaunchActor::CSimpleLaunch
					{
						TCVector<CStr> Params
							{
								"--code-signing-manager-sign-files"
								, "--format"
								, "detached"
								, "--input"
								, _Input
								, "--authority"
								, AuthorityName
								, "--signing-cert"
								, SigningCertName
							}
						;
						Params.f_Insert(_ExtraParams);

						return
							{
								CloudClientDirectory + "/MalterlibCloud" + CFile::mc_ExecutableExtension
								, fGetParams(Params)
								, CloudClientDirectory
								, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
							}
						;
					}
				;

				for (CStr const &Extension : TCVector<CStr>{".sig", ".crt", ".tst", ".pq.sig", ".pq.crt"})
				{
					DMibTestPath("Input {}"_f << Extension);
					CStr Prefix = RootDirectory / "DetachedInput";
					CFile::fs_WriteStringToFile(Prefix + Extension, "Input", false);

					auto Result = co_await CProcessLaunchActor::fs_LaunchSimple(fSignDetached(Prefix + Extension, {"--output", Prefix})).f_Wrap();
					bool bSigned = !!Result;
					DMibExpectFalse(bSigned);
					DMibExpect(CFile::fs_ReadStringFromFile(Prefix + Extension), ==, "Input");
				}

				CStr OutputPath = RootDirectory / "Detached/Binding";
				auto Result = co_await CProcessLaunchActor::fs_LaunchSimple(fSignDetached(TestFilePath, {"--output", OutputPath})).f_Wrap();
				DMibAssertNoException(Result.f_Access());

				auto Signature = CFile::fs_ReadFile(OutputPath + ".sig");
				auto SigningCertificate = CFile::fs_ReadFile(OutputPath + ".crt");

				DMibExpectTrue(CFile::fs_ReadStringFromFile(OutputPath + ".crt").f_StartsWith("-----BEGIN CERTIFICATE-----"));
				DMibExpectTrue
					(
						CPublicCrypto::fs_VerifySignature
						(
							CFile::fs_ReadFile(TestFilePath).f_ToSecure()
							, CCertificate::fs_GetCertificatePublicKey(SigningCertificate).f_ToSecure()
							, Signature.f_ToSecure()
							, EDigestType_SHA512
						)
					)
				;
				DMibExpectNoException(fg_ParseTimestampToken(CFile::fs_ReadFile(OutputPath + ".tst")));

				auto fDigest = [](CStr const &_Path)
					{
						return CHash_SHA512::fs_DigestFromData(CFile::fs_ReadFile(_Path)).f_GetString();
					}
				;
				CStr Message
					= "Malterlib post-quantum code signature 1\nFormat: Detached\nContent: {}\nCertificate: {}\nSignature: {}\nTimestampToken: {}\n"_f
					<< fDigest(TestFilePath)
					<< fDigest(OutputPath + ".crt")
					<< fDigest(OutputPath + ".sig")
					<< fDigest(OutputPath + ".tst")
				;
				DMibExpectTrue
					(
						CPublicCrypto::fs_VerifySignature
						(
							CSecureByteVector((uint8 const *)Message.f_GetStr(), Message.f_GetLen())
							, CCertificate::fs_GetCertificatePublicKey(CFile::fs_ReadFile(OutputPath + ".pq.crt")).f_ToSecure()
							, CFile::fs_ReadFile(OutputPath + ".pq.sig").f_ToSecure()
						)
					)
				;

				auto DirectoryResult = co_await CProcessLaunchActor::fs_LaunchSimple(fSignDetached(RootDirectory / "Detached", {})).f_Wrap();
				DMibAssertTrue(!DirectoryResult);
				DMibExpect(DirectoryResult.f_GetExceptionStr().f_Find("Detached signing requires a single regular file"), >=, 0);

				auto StdoutResult = co_await CProcessLaunchActor::fs_LaunchSimple(fSignDetached(TestFilePath, {"--stdout"})).f_Wrap();
				DMibAssertTrue(!StdoutResult);
				DMibExpect(StdoutResult.f_GetExceptionStr().f_Find("--format detached writes five files. Omit --stdout."), >=, 0);
			}

			{
				DMibTestPath("Sign and Verify File");

				auto SignResult = co_await CProcessLaunchActor::fs_LaunchSimple
					(
						CProcessLaunchActor::CSimpleLaunch
						{
							CloudClientDirectory + "/MalterlibCloud" + CFile::mc_ExecutableExtension
							, fGetParams({"--code-signing-manager-sign-files", "--input", TestFilePath, "--authority", AuthorityName, "--signing-cert", SigningCertName, "--stdout"})
							, CloudClientDirectory
							, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
						}
					)
					.f_Wrap()
				;
				DMibAssertNoException(SignResult.f_Access());

				CEJsonSorted SignatureJson = CEJsonSorted::fs_FromString(SignResult->f_GetStdOut());

				TCVector<CByteVector> TrustedCAs;
				TrustedCAs.f_InsertLast(AuthorityCertificate);

				auto fVerifyFiles = fg_VerifyFiles(fg_TempCopy(TestFilePath), fg_TempCopy(SignatureJson), fg_TempCopy(TrustedCAs), fg_TempCopy(VerifyOptions));
				auto VerifyResult = co_await fVerifyFiles().f_Wrap();
				DMibExpectTrue(VerifyResult);
			}

			{
				DMibTestPath("Verify Fails with Modified File");

				auto SignResult = co_await CProcessLaunchActor::fs_LaunchSimple
					(
						CProcessLaunchActor::CSimpleLaunch
						{
							CloudClientDirectory + "/MalterlibCloud" + CFile::mc_ExecutableExtension
							, fGetParams({"--code-signing-manager-sign-files", "--input", TestFilePath, "--authority", AuthorityName, "--signing-cert", SigningCertName, "--stdout"})
							, CloudClientDirectory
							, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
						}
					)
					.f_Wrap()
				;
				DMibAssertNoException(SignResult.f_Access());
				CEJsonSorted SignatureJson = CEJsonSorted::fs_FromString(SignResult->f_GetStdOut());

				CFile::fs_WriteStringToFile(TestFilePath, "Modified content");

				TCVector<CByteVector> TrustedCAs;
				TrustedCAs.f_InsertLast(AuthorityCertificate);

				auto fVerifyFiles = fg_VerifyFiles(fg_TempCopy(TestFilePath), fg_TempCopy(SignatureJson), fg_TempCopy(TrustedCAs), fg_TempCopy(VerifyOptions));
				auto VerifyResult = co_await fVerifyFiles().f_Wrap();
				DMibExpectFalse(VerifyResult);

				CFile::fs_WriteStringToFile(TestFilePath, "This is a test file for code signing.\nIt has multiple lines.\n");
			}

			{
				DMibTestPath("Sign Directory");

				CStr TestDirPath = RootDirectory + "/TestSignDir";
				CFile::fs_CreateDirectory(TestDirPath);
				CFile::fs_WriteStringToFile(TestDirPath + "/File1.txt", "Content of file 1");
				CFile::fs_WriteStringToFile(TestDirPath + "/File2.txt", "Content of file 2");
				CFile::fs_CreateDirectory(TestDirPath + "/SubDir");
				CFile::fs_WriteStringToFile(TestDirPath + "/SubDir/File3.txt", "Content of file 3");
				CFile::fs_WriteStringToFile(TestDirPath + "/Program", "Program");
				CFile::fs_WriteStringToFile(TestDirPath + "/GroupProgram", "Program");
				CFile::fs_SetAttributes(TestDirPath + "/GroupProgram", EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_GroupExecute | EFileAttrib_UnixAttributesValid);
				CFile::fs_SetAttributes(TestDirPath + "/Program", EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute | EFileAttrib_UnixAttributesValid);

				auto SignResult = co_await CProcessLaunchActor::fs_LaunchSimple
					(
						CProcessLaunchActor::CSimpleLaunch
						{
							CloudClientDirectory + "/MalterlibCloud" + CFile::mc_ExecutableExtension
							, fGetParams({"--code-signing-manager-sign-files", "--input", TestDirPath, "--authority", AuthorityName, "--signing-cert", SigningCertName, "--stdout"})
							, CloudClientDirectory
							, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
						}
					)
					.f_Wrap()
				;
				DMibAssertNoException(SignResult.f_Access());

				CEJsonSorted SignatureJson = CEJsonSorted::fs_FromString(SignResult->f_GetStdOut());
				DMibExpect(SignatureJson["InputType"].f_String(), ==, "Directory");

				TCVector<CByteVector> TrustedCAs;
				TrustedCAs.f_InsertLast(AuthorityCertificate);

				auto fVerifyFiles = fg_VerifyFiles(fg_TempCopy(TestDirPath), fg_TempCopy(SignatureJson), fg_TempCopy(TrustedCAs), fg_TempCopy(VerifyOptions));
				auto VerifyResult = co_await fVerifyFiles().f_Wrap();
				DMibExpectNoException(VerifyResult.f_Access());

				auto fSign = [&](TCVector<CStr> _Params) -> TCUnsafeFuture<CProcessLaunchActor::CSimpleLaunchResult>
					{
						TCVector<CStr> Params{"--code-signing-manager-sign-files", "--authority", AuthorityName, "--signing-cert", SigningCertName};
						Params.f_Insert(_Params);

						co_return co_await CProcessLaunchActor::fs_LaunchSimple
							(
								CProcessLaunchActor::CSimpleLaunch
								{
									CloudClientDirectory + "/MalterlibCloud" + CFile::mc_ExecutableExtension
									, fGetParams(Params)
									, CloudClientDirectory
									, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
								}
							)
						;
					}
				;

				for (CStr const &OutputPath : TCVector<CStr>{TestDirPath, TestDirPath + "/SubDir/Signature.json"})
				{
					DMibTestPath("Output {}"_f << CFile::fs_GetFile(OutputPath));
					auto Result = co_await fSign({"--input", TestDirPath, "--output", OutputPath}).f_Wrap();
					bool bSigned = !!Result;
					DMibAssertFalse(bSigned);
					DMibExpect(Result.f_GetExceptionStr().f_Find("would change the signed input"), >=, 0);
				}
				DMibExpectFalse(CFile::fs_FileExists(TestDirPath + "/SubDir/Signature.json"));

				auto TrailingSlashResult = co_await fSign({"--input", TestDirPath + "/"}).f_Wrap();
				DMibExpectNoException(TrailingSlashResult.f_Access());
				DMibExpectTrue(CFile::fs_FileExists(TestDirPath + ".signature.json"));
				DMibExpectFalse(CFile::fs_FileExists(TestDirPath + "/.signature.json"));
			}

			co_return {};
		};
	}

	DMibTestRegister(CCodeSigningManager_Tests, Malterlib::Cloud);
}

