// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Process/ProcessLaunchActor>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/DistributedAppInterfaceLaunch>
#include <Mib/Concurrency/DistributedTrustTestHelpers>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/DistributedAppInterface>
#include <Mib/Concurrency/DistributedActorTrustManagerProxy>
#include <Mib/Concurrency/DistributedAppLaunchHelper>
#include <Mib/Concurrency/DistributedAppTestHelpers>
#include <Mib/Cloud/AppManager>
#include <Mib/Cloud/CloudManager>
#include <Mib/Cloud/VersionManager>
#include <Mib/Cryptography/RandomID>
#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Cloud/App/AppManager>
#include <Mib/Cloud/App/CloudManager>
#include <Mib/Cloud/App/VersionManager>
#include <Mib/File/ChangeNotificationActor>
#include <Mib/Concurrency/LogError>

using namespace NMib;
using namespace NMib::NConcurrency;
using namespace NMib::NFile;
using namespace NMib::NStr;
using namespace NMib::NProcess;
using namespace NMib::NContainer;
using namespace NMib::NCryptography;
using namespace NMib::NCloud;
using namespace NMib::NStorage;
using namespace NMib::NEncoding;
using namespace NMib::NAtomic;
using namespace NMib::NNetwork;
using namespace NMib::NTest;
using namespace NMib::NFunction;

namespace NMib::NCloud
{
	// Wakes the tests that wait for their state to change, so that they wait for the events that change it instead of polling it
	struct CTestStateChanges : CAllowUnsafeThis
	{
		void f_Changed();
		TCFuture<bool> f_WaitForChange(umint _Generation, fp64 _Timeout);
		TCUnsafeFuture<void> f_WaitFor(CStr _Description, fp64 _Timeout, TCFunction<bool ()> _fDone);

		TCVector<TCPromise<void>> m_Waiting;
		umint m_Generation = 0;
	};

	struct CAppManagerTestHelper : CAllowUnsafeThis
	{
		enum EOption
		{
			EOption_None                              = 0
			, EOption_EnableOtherOutput               = DMibBit(0)
			, EOption_EnableVersionManager            = DMibBit(1)
			, EOption_LaunchTestAppInApp              = DMibBit(2)
			, EOption_DisablePatchMonitoring          = DMibBit(3)
			, EOption_DisableDiskMonitoring           = DMibBit(4)
			, EOption_DisableApplicationStatusSensors = DMibBit(5)
			, EOption_DisableEncryptionStatusSensors  = DMibBit(6)
		};

		struct CAppManagerInfo
		{
			CStr const &f_GetHostID() const;

			TCSharedPointer<TCDistributedActorInterfaceWithID<CDistributedActorTrustManagerInterface>> m_pTrustInterface;
			TCDistributedActor<CAppManagerInterface> m_Interface;
			CDistributedActorTrustManager_Address m_Address;
			TCOptional<CDistributedApp_LaunchInfo> m_Launch;
			CStr m_RootDirectory;
			CStr m_Name;
		};

		struct CState
		{
			CState(CStr const &_RootDirectory, EOption _Options, fp64 _Timeout);
			~CState();

			CState(CState &&_Other) = delete;
			CState(CState const &_Other) = delete;

			CStr m_ProgramDirectory = CFile::fs_GetProgramDirectory();
			CStr m_RootDirectory;

			TCMap<CStr, CPermissionRequirements> m_CloudManagerPermissionsForTest = {{"CloudManager/ReadAll", {}}};
			TCMap<CStr, CPermissionRequirements> m_VersionManagerPermissionsForTest = {{"Application/WriteAll", {}}, {"Application/ReadAll", {}}, {"Application/TagAll", {}}};

			CStr m_TestHostID;
			CDistributedActorTrustManager_Address m_ServerAddress;

			CTrustManagerTestHelper m_TrustManagerState;
			TCActor<CDistributedActorTrustManager> m_TrustManager;
			TCOptional<CTrustedSubscriptionTestHelper> m_Subscriptions;
			TCActor<CDistributedApp_LaunchHelper> m_LaunchHelper;

			CVersionManagerHelper m_VersionManagerHelper{m_ProgramDirectory / "TestApps/VersionManager"};
			CVersionManagerHelper::CPackageInfo m_PackageInfo;

			CStr m_CloudClientHostID;
			CStr m_TestAppArchive;

			CStr m_VersionManagerDirectory;
			TCOptional<CDistributedApp_LaunchInfo> m_VersionManagerLaunch;
			CDistributedActorTrustManager_Address m_VersionManagerServerAddress;
			CStr m_VersionManagerHostID;
			TCDistributedActor<CVersionManager> m_VersionManager;

			CStr m_CloudManagerDirectory;
			TCOptional<CDistributedApp_LaunchInfo> m_CloudManagerLaunch;
			CStr m_CloudClientDirectory;
			CStr m_CloudManagerHostID;
			TCDistributedActor<CCloudManager> m_CloudManager;
			CDistributedActorTrustManager_Address m_CloudManagerServerAddress;

			TCMap<CStr, CAppManagerInfo> m_AppManagerInfos;
			TCSet<CStr> m_AppManagerHosts;
			TCVector<COnScopeExitShared> m_InProcessLaunchScopes;

			TCActor<CDistributedAppLogForwarder> m_LogForwarder;
			TCActor<CFileChangeNotificationActor> m_FileChangeNotificationActor;
			TCVector<CActorSubscription> m_FileChangeSubscriptions;

			TCVector<CStr> m_ExtraAppManagerParams; /// Added to the parameters of each AppManager the helper launches

			umint m_nAppManagers = 0;
			fp64 m_Timeout = 60.0;
			EOption m_Options = EOption_None;
			bool m_bDestroyed = false; // Set when f_Destroy starts
		};

		CAppManagerTestHelper(CStr const &_RootDirectory, EOption _Options, fp64 _Timeout);

		template <typename tf_CHostID, typename tf_CPermissions>
		static auto fs_Permissions(tf_CHostID &&_HostID, tf_CPermissions &&_Permissions);

		template <typename tf_CNamespace, typename tf_CHosts>
		static auto fs_NamespaceHosts(tf_CNamespace &&_Namespace, tf_CHosts &&_Hosts);

		static auto fs_SignalApplicationChanges(TCDistributedActor<CAppManagerInterface> _Interface, TCSharedPointer<CTestStateChanges> _pChanges) -> TCFuture<TCActorSubscriptionWithID<>>;
#ifndef DPlatformFamily_Windows
		static TCFuture<bool> fs_KillCommandIfRunning(CStr _CommandIDPath);
#endif

		TCFuture<void> f_SetupTrust();
		TCFuture<void> f_InstallTestApp(CStr _Name = "TestApp", CStr _Tag = "TestTag", CStr _Group = "TestGroup", CStr _VersionManagerApplication = "TestApp");
		TCFuture<void> f_CheckCloudManager(umint _Sequence);
		TCFuture<void> f_Setup(umint _nAppManagers);
		TCFuture<void> f_StopCloudManager();
		TCFuture<void> f_StartCloudManager();
		TCFuture<void> f_StopAppManager(CStr _HostID);
		TCFuture<void> f_StartAppManager(CStr _HostID);
		TCFuture<void> f_SignalFileChanges(TCSharedPointer<CTestStateChanges> _pChanges, CStr _FileName);
		TCFuture<void> f_Destroy();
		CStr f_RootDirectory();

		TCFuture<NStr::CStr> f_LaunchTool(NStr::CStr _Executable, NContainer::TCVector<NStr::CStr> _Params, NStr::CStr _WorkingDir = {});

		TCFuture<CProcessLaunchActor::CSimpleLaunchResult> f_LaunchSimple(NStr::CStr _Executable, NContainer::TCVector<NStr::CStr> _Params, NStr::CStr _WorkingDir = {});

		static auto constexpr mc_WaitForSubscriptions = EDistributedActorTrustManagerOrderingFlag_WaitForSubscriptions;

		TCSharedPointer<CState> m_pState;

	private:
		CFutureCoroutineContextOnResumeScopeAwaiter fp_CheckDestroyedOnResume() const;
		TCFuture<void> fp_SetupCloudClientTrust();
		TCVector<CStr> fp_AppManagerParams() const;
	};
}

#include "Test_Malterlib_Cloud_AppManager.hpp"
