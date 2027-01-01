// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Network/Socket>
#include <Mib/Test/Exception>

#include "Test_Malterlib_Cloud_AppManager.h"
#include "../Apps/AppManager/Source/Environment/Malterlib_Cloud_App_AppManager_EnvironmentSettings.h"
#include "../Apps/AppManager/Source/EnvironmentTypes/Malterlib_Cloud_App_AppManager_Container.h"
#include "../Apps/AppManager/Source/EnvironmentTypes/Malterlib_Cloud_App_AppManager_EnvironmentVMDataDisk.h"
#include "../Apps/AppManager/Source/EnvironmentTypes/Malterlib_Cloud_App_AppManager_EnvironmentVMWindowHost.h"

#ifdef DPlatformFamily_Windows
#	include <Windows.h>
#else
#	include <Mib/Core/PlatformSpecific/PosixUser>
#	include <unistd.h>
#endif

namespace
{
	fp64 g_Timeout = 120.0 * NMib::NTest::gc_TimeoutMultiplier;

	bool fg_AgentPatchesOS(NMib::NCloud::CAppManagerInterface::EEnvironmentType _Type, bool _bReadOnly)
	{
		NMib::NCloud::NAppManager::CEnvironmentSettings Settings;
		Settings.m_Type = _Type;
		Settings.m_bContainerReadOnly = _bReadOnly;

		return Settings.f_Traits().m_bAgentPatchesOS;
	}

#ifdef DPlatformFamily_macOS
	// Returns the size of the last APFS container in the partitions of a disk image, or 0 without one.
	uint64 fg_GetAPFSContainerSize(CStr const &_ImagePath)
	{
		CFile File;
		File.f_Open(_ImagePath, EFileOpen_Read | EFileOpen_ShareAll);

		uint64 Size = 0;
		for (umint iPartition = 0; iPartition < 4; ++iPartition)
		{
			uint64 FirstBlock = 0;
			File.f_SetPosition(1024 + iPartition * 128 + 32);
			File.f_Read(&FirstBlock, sizeof(FirstBlock));
			if (!FirstBlock)
				break;

			struct
			{
				ch8 m_Magic[4];
				uint32 m_BlockSize;
				uint64 m_nBlocks;
			} Container;
			File.f_SetPosition(FirstBlock * 512 + 32);
			File.f_Read(&Container, sizeof(Container));
			if (CStr(Container.m_Magic, 4) == "NXSB")
				Size = Container.m_nBlocks * Container.m_BlockSize;
		}

		return Size;
	}

	// Instead of formatting the volume of the disk image, writes one range of data to it that the copy needs several blocks for
	struct CFixedVolumeLauncher : public NMib::NCloud::NAppManager::CProcessLauncherActor
	{
		CFixedVolumeLauncher(CStr const &_ImagePath);

		TCFuture<CLaunchResult> f_LaunchShortCommand(CLaunch _Launch, fp64 _Timeout) override;

	private:
		CStr mp_VolumePath;
	};

	CFixedVolumeLauncher::CFixedVolumeLauncher(CStr const &_ImagePath)
		: mp_VolumePath(_ImagePath + ".volume")
	{
	}

	auto CFixedVolumeLauncher::f_LaunchShortCommand(CLaunch _Launch, fp64 _Timeout) -> TCFuture<CLaunchResult>
	{
		co_await
			(
				g_Dispatch / [VolumePath = mp_VolumePath]
				{
					CByteVector Data;
					Data.f_SetLen(4 * 1024 * 1024);
					NMemory::fg_ObjectSet(Data.f_GetArray(), 0x55, Data.f_GetLen());

					CFile Volume;
					Volume.f_Open(VolumePath, EFileOpen_Write | EFileOpen_DontTruncate | EFileOpen_ShareAll);
					Volume.f_Write(Data.f_GetArray(), Data.f_GetLen());
				}
			)
		;

		CLaunchResult Result;
		Result.m_ExitCode = 0;

		co_return fg_Move(Result);
	}

	// Returns how often the creation checked whether it was aborted
	TCFuture<umint> fg_CountDataDiskChecks(CStr _ImagePath, fp64 _MaxStepSeconds)
	{
		TCActor<CFixedVolumeLauncher> Launcher = fg_Construct<CFixedVolumeLauncher>(_ImagePath);
		auto DestroyLauncher = co_await fg_AsyncDestroy(Launcher);

		TCSharedPointer<umint> pChecks = fg_Construct(umint(0));
		co_await NMib::NCloud::NAppManager::fg_CreateEnvironmentVMDataDisk
			(
				Launcher
				, _ImagePath
				, 1
				, g_ActorFunctor / [pChecks]() -> TCFuture<void>
				{
					++*pChecks;
					co_return {};
				}
				, _MaxStepSeconds
			)
		;

		co_return *pChecks;
	}

	// Copies the partition out of a disk image, so that fsck_apfs can check it.
	void fg_ExtractPartition(CStr const &_ImagePath, CStr const &_VolumePath)
	{
		CFile Image;
		Image.f_Open(_ImagePath, EFileOpen_Read | EFileOpen_ShareAll);

		uint64 Blocks[2] = {};
		Image.f_SetPosition(1024 + 32);
		Image.f_Read(Blocks, sizeof(Blocks));

		uint64 Size = (Blocks[1] + 1 - Blocks[0]) * 512;
		CFile Volume;
		Volume.f_Open(_VolumePath, EFileOpen_Write | EFileOpen_ShareAll);
		Volume.f_SetLength(Size);

		CByteVector Empty;
		Empty.f_SetLen(1024 * 1024);
		NMemory::fg_MemClear(Empty.f_GetArray(), Empty.f_GetLen());
		for (uint64 Position = 0; Position < Size;)
		{
			CByteVector Data;
			Data.f_SetLen(umint(fg_Min(Size - Position, uint64(Empty.f_GetLen()))));
			Image.f_SetPosition(Blocks[0] * 512 + Position);
			Image.f_Read(Data.f_GetArray(), Data.f_GetLen());
			if (NMemory::fg_MemCmp(Data.f_GetArray(), Empty.f_GetArray(), Data.f_GetLen()) != 0)
			{
				Volume.f_SetPosition(Position);
				Volume.f_Write(Data.f_GetArray(), Data.f_GetLen());
			}
			Position += Data.f_GetLen();
		}
	}
#endif
}

struct CAppManager_Environment_Tests : public NMib::NTest::CTest
{
	void f_DoTests();
};

void CAppManager_Environment_Tests::f_DoTests()
{
	DMibTestSuite("General") -> TCFuture<void>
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

		CAppManagerTestHelper AppManagerTestHelper("AppManagerEnvironmentTests", Options, g_Timeout);

		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(1);

		auto &AppManagerInfo = *AppManagerTestHelper.m_pState->m_AppManagerInfos.f_FindAny();
		auto &Interface = AppManagerInfo.m_Interface;

		auto fGetEnvironments = [&]() -> TCUnsafeFuture<TCMap<CStr, CAppManagerInterface::CEnvironmentInfo>>
			{
				co_return co_await Interface.f_CallActor(&CAppManagerInterface::f_GetEnvironments)().f_Timeout(g_Timeout, "Timed out enumerating environments");
			}
		;

		{
			DMibTestPath("Initial");

			auto Environments = co_await fGetEnvironments();
			DMibExpect(Environments.f_GetLen(), ==, 0u);
		}

		{
			DMibTestPath("Add Local");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Local;
			Settings.m_AutoStart = false;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("TestEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");
		}

		{
			DMibTestPath("List Added");

			auto Environments = co_await fGetEnvironments();
			DMibExpect(Environments.f_GetLen(), ==, 1u);

			auto pEnvironment = Environments.f_FindEqual("TestEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			DMibExpect(pEnvironment->m_Type, ==, CAppManagerInterface::EEnvironmentType_Local);
			DMibExpect(pEnvironment->m_bAutoStart, ==, false);
			DMibExpectTrue(pEnvironment->m_Applications.f_IsEmpty());
		}

		{
			DMibTestPath("Duplicate Add");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Local;

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("TestEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment").f_Wrap();
			DMibExpectFalse(Result);
		}

		{
			DMibTestPath("Name Differing In Case");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Local;

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("testenv", Settings).f_Timeout(g_Timeout, "Timed out adding environment").f_Wrap();
			DMibExpectFalse(Result);
			if (!Result)
				DMibExpectTrue(Result.f_GetExceptionStr().f_Find("only in case") >= 0);
		}

		{
			DMibTestPath("Container Without Image");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Container;

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("ContainerEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment").f_Wrap();
			DMibExpectFalse(Result);
		}

		{
			DMibTestPath("Parent Application Missing");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Local;
			Settings.m_ParentApplication = CStr("NoSuchApp");

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("ConfinedEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment").f_Wrap();
			DMibExpectFalse(Result);
		}

		{
			DMibTestPath("Add Container");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Container;
			Settings.m_ContainerImage = CStr("ubuntu:24.04");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("ContainerEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");
		}

		{
			DMibTestPath("Change Settings");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_ContainerNetwork = CStr("bridge");
			Settings.m_MemoryLimitMB = 512;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentChangeSettings)("ContainerEnv", Settings).f_Timeout(g_Timeout, "Timed out changing environment settings");

			auto Environments = co_await fGetEnvironments();
			auto pEnvironment = Environments.f_FindEqual("ContainerEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			DMibExpect(pEnvironment->m_ContainerNetwork, ==, "bridge");
			DMibExpect(pEnvironment->m_MemoryLimitMB, ==, 512u);
			DMibExpect(pEnvironment->m_ContainerImage, ==, "ubuntu:24.04");
			DMibExpectTrue(pEnvironment->m_AgentApplication.f_StartsWith("SelfUpdate.Linux-"));
		}

		// Give the client environment permissions and withhold host access so the fixture can check the additional permission gate.
		{
			DMibTestPath("Host Access Denied");

			CAppManagerInterface::CEnvironmentSettings NetworkSettings;
			NetworkSettings.m_ContainerNetwork = CStr("host");

			auto NetworkResult = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentChangeSettings)
				("ContainerEnv", NetworkSettings)
				.f_Timeout(g_Timeout, "Timed out changing environment settings")
				.f_Wrap()
			;
			DMibExpectFalse(NetworkResult);
			if (!NetworkResult)
				DMibExpectTrue(NetworkResult.f_GetExceptionStr().f_Find("Access denied") >= 0);

			CAppManagerInterface::CEnvironmentSettings ArgumentSettings;
			ArgumentSettings.m_ContainerExtraArguments = TCVector<CStr>{"--privileged"};

			auto ArgumentResult = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentChangeSettings)
				("ContainerEnv", ArgumentSettings)
				.f_Timeout(g_Timeout, "Timed out changing environment settings")
				.f_Wrap()
			;
			DMibExpectFalse(ArgumentResult);

			CAppManagerInterface::CEnvironmentSettings JoinSettings;
			JoinSettings.m_ContainerNetwork = CStr("container:OtherContainer");

			auto JoinResult = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentChangeSettings)
				("ContainerEnv", JoinSettings)
				.f_Timeout(g_Timeout, "Timed out changing environment settings")
				.f_Wrap()
			;
			DMibExpectFalse(JoinResult);
			if (!JoinResult)
				DMibExpectTrue(JoinResult.f_GetExceptionStr().f_Find("Access denied") >= 0);

			CAppManagerInterface::CEnvironmentSettings DependencySettings;
			DependencySettings.m_OSDependencies = TCVector<CStr>{"htop"};

			auto DependencyResult = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentChangeSettings)
				("TestEnv", DependencySettings)
				.f_Timeout(g_Timeout, "Timed out changing environment settings")
				.f_Wrap()
			;
			DMibExpectFalse(DependencyResult);
			if (!DependencyResult)
				DMibExpectTrue(DependencyResult.f_GetExceptionStr().f_Find("Access denied") >= 0);

			CAppManagerInterface::CEnvironmentSettings AddSettings;
			AddSettings.m_Type = CAppManagerInterface::EEnvironmentType_Container;
			AddSettings.m_ContainerImage = CStr("ubuntu:24.04");
			AddSettings.m_ContainerExtraMounts = TCMap<CStr, CStr>{{"/", "/Host"}};
			AddSettings.m_AutoStart = false;

			auto AddResult = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("MountEnv", AddSettings).f_Timeout(g_Timeout, "Timed out adding environment").f_Wrap();
			DMibExpectFalse(AddResult);

			auto Environments = co_await fGetEnvironments();
			DMibExpectTrue(Environments.f_FindEqual("MountEnv") == nullptr);
			auto pEnvironment = Environments.f_FindEqual("ContainerEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			if (pEnvironment)
			{
				DMibExpect(pEnvironment->m_ContainerNetwork, ==, "bridge");
				DMibExpectTrue(pEnvironment->m_ContainerExtraArguments.f_IsEmpty());
			}
		}

		{
			DMibTestPath("Invalid Change Settings");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_ContainerImage = CStr("");

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentChangeSettings)
				("ContainerEnv", Settings)
				.f_Timeout(g_Timeout, "Timed out changing environment settings")
				.f_Wrap()
			;
			DMibExpectFalse(Result);
		}

#ifdef DPlatformFamily_macOS
		{
			DMibTestPath("Fractional CPUs With Apple Container");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Container;
			Settings.m_ContainerRuntime = CStr("AppleContainer");
			Settings.m_ContainerImage = CStr("ubuntu:24.04");
			Settings.m_CPULimit = 1.5;
			Settings.m_AutoStart = false;

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("FractionalEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment").f_Wrap();
			DMibExpectFalse(Result);
			if (!Result)
				DMibExpectTrue(Result.f_GetExceptionStr().f_Find("whole number of CPUs") >= 0);
		}

		{
			DMibTestPath("Parent Application With Apple Container");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Container;
			Settings.m_ContainerImage = CStr("ubuntu:24.04");
			Settings.m_ParentApplication = CStr("EnvApp");
			Settings.m_AutoStart = false;

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("ParentAppleEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment").f_Wrap();
			DMibExpectFalse(Result);
			if (!Result)
				DMibExpectTrue(Result.f_GetExceptionStr().f_Find("need the Colima container runtime") >= 0);
		}

		// The backing file can be deleted while its mount remains in the Colima VM. Unmount the volume before removing the file.
		{
			DMibTestPath("Colima Data Image Keeps Runtime");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Container;
			Settings.m_ContainerRuntime = CStr("Colima");
			Settings.m_ContainerImage = CStr("ubuntu:24.04");
			Settings.m_AutoStart = false;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("ColimaDataEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			co_await
				(
					g_Dispatch / [DataDirectory = AppManagerInfo.m_RootDirectory / ".Environment/ColimaDataEnv/Data"]
					{
						CFile::fs_CreateDirectory(DataDirectory);
						CFile::fs_WriteStringToFile(DataDirectory / "DataDisk.img", "");
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating data image")
			;

			CAppManagerInterface::CEnvironmentSettings ChangeSettings;
			ChangeSettings.m_ContainerRuntime = CStr("AppleContainer");

			auto ChangeResult = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentChangeSettings)
				("ColimaDataEnv", ChangeSettings)
				.f_Timeout(g_Timeout, "Timed out changing environment settings")
				.f_Wrap()
			;
			DMibExpectFalse(ChangeResult);
			if (!ChangeResult)
				DMibExpectTrue(ChangeResult.f_GetExceptionStr().f_Find("The data volume of environment 'ColimaDataEnv' exists") >= 0);

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRemove)("ColimaDataEnv").f_Timeout(g_Timeout, "Timed out removing environment");
		}
#endif

		{
			DMibTestPath("Account For An Application That Stores An Environment");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_Add)
				("StorageApp", CAppManagerInterface::CApplicationAdd{}, CAppManagerInterface::CApplicationSettings{})
				.f_Timeout(g_Timeout, "Timed out adding application")
			;

#ifndef DPlatformFamily_Linux
			TCVector<CStr> SharedNames = {"storageapp"};
#	ifdef DPlatformFamily_Windows
			SharedNames.f_Insert("StorageApp.");
#	endif
			for (auto &SharedName : SharedNames)
			{
				DMibTestPath(SharedName);

				auto SharedResult = co_await Interface.f_CallActor(&CAppManagerInterface::f_Add)
					(SharedName, CAppManagerInterface::CApplicationAdd{}, CAppManagerInterface::CApplicationSettings{})
					.f_Timeout(g_Timeout, "Timed out adding application")
					.f_Wrap()
				;
				DMibExpectFalse(SharedResult);
				if (!SharedResult)
					DMibExpectTrue(SharedResult.f_GetExceptionStr().f_Find("would share the directory of application 'StorageApp'") >= 0);
			}
#endif

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Container;
#ifdef DPlatformFamily_macOS
			Settings.m_ContainerRuntime = CStr("Colima");
#endif
			Settings.m_ContainerImage = CStr("ubuntu:24.04");
			Settings.m_ParentApplication = CStr("StorageApp");
			Settings.m_AutoStart = false;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("ParentEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			CAppManagerInterface::CApplicationChangeSettings ChangeSettings;
			CAppManagerInterface::CApplicationSettings ApplicationSettings;
			ApplicationSettings.m_RunAsUser = CStr("nobody");

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_ChangeSettings)
				("StorageApp", ChangeSettings, ApplicationSettings)
				.f_Timeout(g_Timeout, "Timed out changing application settings")
				.f_Wrap()
			;
			DMibExpectFalse(Result);
			if (!Result)
				DMibExpectTrue(Result.f_GetExceptionStr().f_Find("Environment 'ParentEnv' uses the directory of the application") >= 0);

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRemove)("ParentEnv").f_Timeout(g_Timeout, "Timed out removing environment");
			co_await Interface.f_CallActor(&CAppManagerInterface::f_Remove)("StorageApp", CAppManagerInterface::CApplicationRemove()).f_Timeout(g_Timeout, "Timed out removing application");
		}

		{
			DMibTestPath("Account For An Agent Application That Is Added Later");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Container;
			Settings.m_ContainerImage = CStr("ubuntu:24.04");
			Settings.m_AgentApplication = CStr("LaterAgent");
			Settings.m_AutoStart = false;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("LaterAgentEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			CAppManagerInterface::CApplicationSettings ApplicationSettings;
			ApplicationSettings.m_RunAsUser = CStr("nobody");

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_Add)
				("LaterAgent", CAppManagerInterface::CApplicationAdd{}, ApplicationSettings)
				.f_Timeout(g_Timeout, "Timed out adding application")
				.f_Wrap()
			;
			DMibExpectFalse(Result);
			if (!Result)
				DMibExpectTrue(Result.f_GetExceptionStr().f_Find("Environment 'LaterAgentEnv' uses the directory of the application") >= 0);

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRemove)("LaterAgentEnv").f_Timeout(g_Timeout, "Timed out removing environment");
		}

		{
			DMibTestPath("Unknown Container Runtime");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Container;
			Settings.m_ContainerRuntime = CStr("/bin/sh");
			Settings.m_ContainerImage = CStr("ubuntu:24.04");
			Settings.m_AutoStart = false;

			auto AddResult = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("RuntimeEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment").f_Wrap();
			DMibExpectFalse(AddResult);
			if (!AddResult)
				DMibExpectTrue(AddResult.f_GetExceptionStr().f_Find("is not a supported container runtime") >= 0);

			CAppManagerInterface::CEnvironmentSettings ChangeSettings;
			ChangeSettings.m_ContainerRuntime = CStr("/bin/sh");

			auto ChangeResult = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentChangeSettings)
				("ContainerEnv", ChangeSettings)
				.f_Timeout(g_Timeout, "Timed out changing environment settings")
				.f_Wrap()
			;
			DMibExpectFalse(ChangeResult);
			if (!ChangeResult)
				DMibExpectTrue(ChangeResult.f_GetExceptionStr().f_Find("is not a supported container runtime") >= 0);
		}

		{
			DMibTestPath("Referencing Application");

			CAppManagerInterface::CApplicationAdd Add;
			CAppManagerInterface::CApplicationSettings Settings;
			Settings.m_LaunchEnvironment = CStr("TestEnv");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_Add)("EnvApp", Add, Settings).f_Timeout(g_Timeout, "Timed out adding application");

			auto Environments = co_await fGetEnvironments();
			auto pEnvironment = Environments.f_FindEqual("TestEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			DMibExpect(pEnvironment->m_Applications.f_GetLen(), ==, 1u);
			DMibExpectTrue(pEnvironment->m_Applications.f_FindEqual("EnvApp") != nullptr);
		}

		{
			DMibTestPath("Move Into Container Rejected");

			CAppManagerInterface::CApplicationChangeSettings ChangeSettings;
			CAppManagerInterface::CApplicationSettings Settings;
			Settings.m_LaunchEnvironment = CStr("ContainerEnv");

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_ChangeSettings)
				("EnvApp", ChangeSettings, Settings)
				.f_Timeout(g_Timeout, "Timed out changing application settings")
				.f_Wrap()
			;
			DMibExpectFalse(Result);
			if (!Result)
				DMibExpectTrue(Result.f_GetExceptionStr().f_Find("cannot move into it from host storage") >= 0);

			auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
			auto pEnvApp = Installed.f_FindEqual("EnvApp");
			DMibAssertTrue(pEnvApp != nullptr);
			if (pEnvApp)
				DMibExpect(pEnvApp->m_LaunchEnvironment, ==, "TestEnv");
		}

		{
			DMibTestPath("Remove Referenced");

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRemove)("TestEnv").f_Timeout(g_Timeout, "Timed out removing environment").f_Wrap();
			DMibExpectFalse(Result);
		}

		{
			DMibTestPath("Start Without AppManager Agent");

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStart)("TestEnv").f_Timeout(g_Timeout, "Timed out starting environment").f_Wrap();
			DMibExpectFalse(Result);
		}

		{
			DMibTestPath("Remove After Last Application");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_Remove)("EnvApp", CAppManagerInterface::CApplicationRemove()).f_Timeout(g_Timeout, "Timed out removing application");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRemove)("TestEnv").f_Timeout(g_Timeout, "Timed out removing environment");

			auto Environments = co_await fGetEnvironments();
			DMibExpect(Environments.f_GetLen(), ==, 1u);
			DMibExpectTrue(Environments.f_FindEqual("TestEnv") == nullptr);
		}

		{
			DMibTestPath("Remove Missing");

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRemove)("TestEnv").f_Timeout(g_Timeout, "Timed out removing environment").f_Wrap();
			DMibExpectFalse(Result);
		}

		{
			DMibTestPath("OS Dependencies Without Executable");

			CStr PackageDirectory = AppManagerTestHelper.f_RootDirectory() / "DependenciesWithoutExecutable";

			co_await
				(
					g_Dispatch / [PackageDirectory]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "DependenciesWithoutExecutable";
						VersionInfo["Version"] = "master/1.0.0";
						VersionInfo["Platform"] = "TestPlatform";
						auto &Dependencies = VersionInfo["ExtraInfo"]["OSDependencies"];
						for (auto &Selector : {CStr("Linux"), CStr("macOS"), CStr("Windows")})
							Dependencies[Selector] = _["invalid;package"];

						CFile::fs_CreateDirectory(PackageDirectory);
						CFile::fs_WriteStringToFile(PackageDirectory / "DependenciesWithoutExecutableVersionInfo.json", VersionInfo.f_ToString());
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating package")
			;

			TCSharedPointer<CTestStateChanges> pChanges = fg_Construct();
			auto ChangeSubscription = co_await CAppManagerTestHelper::fs_SignalApplicationChanges(Interface, pChanges).f_Timeout(g_Timeout, "Timed out subscribing to application changes");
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

			auto AddResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-add", "--from-file", PackageDirectory, "--name", "DependenciesWithoutExecutable"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding application")
			;
			DMibAssert(AddResult.m_ExitCode, ==, 0u);

			CStr Status;
			NTime::CStopwatch Stopwatch{true};
			while (true)
			{
				umint Generation = pChanges->m_Generation;
				auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
				if (auto pApplication = Installed.f_FindEqual("DependenciesWithoutExecutable"))
					Status = pApplication->m_Status;

				if (Status == "No exe" || Status.f_Find("OS dependencies") >= 0)
					break;

				if (!co_await pChanges->f_WaitForChange(Generation, g_Timeout - Stopwatch.f_GetTime()))
					break;
			}

			DMibExpect(Status, ==, "No exe");

			auto RemoveResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-remove", "DependenciesWithoutExecutable"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing application")
			;
			DMibExpect(RemoveResult.m_ExitCode, ==, 0u);
		}

		{
			DMibTestPath("Settings From Version Info Without OS Dependencies");

			CStr PackagesDirectory = AppManagerTestHelper.f_RootDirectory() / "DroppedDependenciesPackages";

			co_await
				(
					g_Dispatch / [PackagesDirectory]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						for (auto &Version : {CStr("1.0.0"), CStr("1.0.1")})
						{
							CStr PackageDirectory = PackagesDirectory / Version;

							CEJsonSorted VersionInfo;
							VersionInfo["Application"] = "DroppedDependencies";
							VersionInfo["Version"] = "master/{}"_f << Version;
							VersionInfo["Platform"] = "TestPlatform";

							if (Version == "1.0.0")
								VersionInfo["ExtraInfo"]["OSDependencies"]["NoSuchOS"] = _["curl"];

							CFile::fs_CreateDirectory(PackageDirectory);
							CFile::fs_WriteStringToFile(PackageDirectory / "DroppedDependenciesVersionInfo.json", VersionInfo.f_ToString());
						}
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating packages")
			;

			auto fLaunch = [&](TCVector<CStr> _Parameters) -> TCUnsafeFuture<uint32>
				{
					auto Result = co_await AppManagerTestHelper.f_LaunchSimple(AppManagerInfo.m_RootDirectory / "AppManager", fg_Move(_Parameters), AppManagerInfo.m_RootDirectory)
						.f_Timeout(g_Timeout, "Timed out running AppManager command")
					;
					co_return Result.m_ExitCode;
				}
			;

			auto fHasDependencies = [&]() -> TCUnsafeFuture<bool>
				{
					auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
					auto pApplication = Installed.f_FindEqual("DroppedDependencies");
					co_return pApplication && !pApplication->m_OSDependencies.f_IsEmpty();
				}
			;

			DMibAssert(co_await fLaunch({"--application-add", "--from-file", PackagesDirectory / "1.0.0", "--name", "DroppedDependencies"}), ==, 0u);
			bool bAddedHasDependencies = co_await fHasDependencies();
			DMibExpectTrue(bAddedHasDependencies);

			DMibAssert(co_await fLaunch({"--application-update-from-file", "--name", "DroppedDependencies", "--update-settings=false", PackagesDirectory / "1.0.1"}), ==, 0u);
			bool bUpdatedHasDependencies = co_await fHasDependencies();
			DMibExpectTrue(bUpdatedHasDependencies);

			DMibAssert(co_await fLaunch({"--application-change-settings", "--name", "DroppedDependencies", "--update-from-version-info"}), ==, 0u);
			bool bReappliedHasDependencies = co_await fHasDependencies();
			DMibExpectFalse(bReappliedHasDependencies);

			DMibExpect(co_await fLaunch({"--application-remove", "DroppedDependencies"}), ==, 0u);
		}

		{
			DMibTestPath("Add Without Settings From Version Info");

			CStr PackageDirectory = AppManagerTestHelper.f_RootDirectory() / "NoSettingsPackage";
			NTime::CTime PayloadTime = NTime::CTimeConvert::fs_FromUnixMilliseconds(1'700'000'000'123);

			auto BlockingActorCheckout = fg_BlockingActor();
			co_await
				(
					g_Dispatch(BlockingActorCheckout) / [PackageDirectory, PayloadTime]
					{
						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "NoSettings";
						VersionInfo["Version"] = "master/1.0.0";
						VersionInfo["Platform"] = "TestPlatform";

						CFile::fs_CreateDirectory(PackageDirectory / "Sub");
						CFile::fs_WriteStringToFile(PackageDirectory / "NoSettingsVersionInfo.json", VersionInfo.f_ToString());
						CFile::fs_WriteStringToFile(PackageDirectory / "Sub/Data.txt", "Data");
						CFile::fs_SetWriteTime(PackageDirectory / "NoSettingsVersionInfo.json", PayloadTime - NTime::CTimeSpanConvert::fs_CreateSpanFromSeconds(60.0));
						CFile::fs_SetWriteTime(PackageDirectory / "Sub/Data.txt", PayloadTime);
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating package")
			;

			auto AddResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-add", "--from-file", PackageDirectory, "--name", "NoSettings", "--settings-from-version-info=false"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding application")
			;
			DMibAssert(AddResult.m_ExitCode, ==, 0u);

			auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
			auto pApplication = Installed.f_FindEqual("NoSettings");
			DMibAssertTrue(pApplication != nullptr);
			DMibExpect(pApplication->m_VersionManagerApplication, ==, "");
			DMibExpect(pApplication->m_VersionInfo.m_Time, ==, PayloadTime);

			auto RemoveResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-remove", "NoSettings"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing application")
			;
			DMibExpect(RemoveResult.m_ExitCode, ==, 0u);
		}

		{
			DMibTestPath("Update Keeps The Launch Environment Of The Administrator");

			CStr PackagesDirectory = AppManagerTestHelper.f_RootDirectory() / "ChosenEnvironmentPackages";

			auto BlockingActorCheckout = fg_BlockingActor();
			co_await
				(
					g_Dispatch(BlockingActorCheckout) / [PackagesDirectory]
					{
						for (auto &Version : {CStr("1.0.0"), CStr("1.0.1")})
						{
							CEJsonSorted VersionInfo;
							VersionInfo["Application"] = "ChosenEnvironment";
							VersionInfo["Version"] = "master/{}"_f << Version;
							VersionInfo["Platform"] = "TestPlatform";
							VersionInfo["ExtraInfo"]["LaunchEnvironment"] = "PackageEnvironment";

							CFile::fs_CreateDirectory(PackagesDirectory / Version);
							CFile::fs_WriteStringToFile(PackagesDirectory / Version / "ChosenEnvironmentVersionInfo.json", VersionInfo.f_ToString());
						}
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating packages")
			;

			TCVector<TCVector<CStr>> Commands =
				{
					{"--application-add", "--from-file", PackagesDirectory / "1.0.0", "--name", "ChosenEnvironment", "--launch-environment", ""}
					, {"--application-update-from-file", "--name", "ChosenEnvironment", PackagesDirectory / "1.0.1"}
				}
			;
			for (auto &Command : Commands)
			{
				DMibTestPath(Command[0]);

				auto Result = co_await AppManagerTestHelper.f_LaunchSimple(AppManagerInfo.m_RootDirectory / "AppManager", Command, AppManagerInfo.m_RootDirectory)
					.f_Timeout(g_Timeout, "Timed out running AppManager command")
				;
				DMibAssert(Result.m_ExitCode, ==, 0u);
			}

			auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
			auto pApplication = Installed.f_FindEqual("ChosenEnvironment");
			DMibAssertTrue(pApplication != nullptr);
			CStr Version = "{}"_f << pApplication->m_Version.m_VersionID;
			DMibExpect(Version, ==, "master/1.0.1");
			DMibExpect(pApplication->m_LaunchEnvironment, ==, "");

			auto RemoveResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-remove", "ChosenEnvironment"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing application")
			;
			DMibExpect(RemoveResult.m_ExitCode, ==, 0u);
		}

#ifndef DPlatformFamily_Windows
		{
			DMibTestPath("Add Keeps The Mode Of Private Package Files And Directories");

			CStr PackageDirectory = AppManagerTestHelper.f_RootDirectory() / "PrivateDirectoryPackage";
			CStr ApplicationDirectory = AppManagerInfo.m_RootDirectory / "App/PrivateDirectory";
			constexpr EFileAttrib c_Private = EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute;
			constexpr EFileAttrib c_PrivateFile = EFileAttrib_UserRead | EFileAttrib_UserWrite;
			constexpr EFileAttrib c_PublicFile = EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_GroupRead | EFileAttrib_EveryoneRead;
			constexpr EFileAttrib c_ReadOnlyFile = EFileAttrib_UserRead | EFileAttrib_GroupRead | EFileAttrib_EveryoneRead;
			constexpr EFileAttrib c_PublicDirectory = c_Private | EFileAttrib_GroupRead | EFileAttrib_GroupExecute | EFileAttrib_EveryoneRead | EFileAttrib_EveryoneExecute;
			constexpr EFileAttrib c_SharedDirectory = c_PublicDirectory | EFileAttrib_GroupWrite | EFileAttrib_EveryoneWrite;
			constexpr EFileAttrib c_ReadOnlyDirectory
				= EFileAttrib_UserRead | EFileAttrib_UserExecute | EFileAttrib_GroupRead | EFileAttrib_GroupExecute | EFileAttrib_EveryoneRead | EFileAttrib_EveryoneExecute
			;

			// Start with identical contents and broader permissions so the forced install must correct modes even when bytes match.
			co_await
				(
					g_Dispatch / [PackageDirectory, ApplicationDirectory]
					{
						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "PrivateDirectory";
						VersionInfo["Version"] = "master/1.0.0";
						VersionInfo["Platform"] = "TestPlatform";

						CFile::fs_CreateDirectory(PackageDirectory / "Private");
						CFile::fs_WriteStringToFile(PackageDirectory / "PrivateDirectoryVersionInfo.json", VersionInfo.f_ToString());
						CFile::fs_WriteStringToFile(PackageDirectory / "Private/Secret.txt", "Secret");
						CFile::fs_WriteStringToFile(PackageDirectory / "Config.ini", "Secret");
						CFile::fs_SetAttributes(PackageDirectory / "Private/Secret.txt", EFileAttrib_UnixAttributesValid | c_PrivateFile);
						CFile::fs_SetAttributes(PackageDirectory / "Config.ini", EFileAttrib_UnixAttributesValid | c_PrivateFile);
						CFile::fs_SetAttributes(PackageDirectory / "Private", EFileAttrib_UnixAttributesValid | c_Private);

						CFile::fs_CreateDirectory(ApplicationDirectory / "Private");
						CFile::fs_SetAttributes(ApplicationDirectory / "Private", EFileAttrib_UnixAttributesValid | c_PublicDirectory);
						CFile::fs_WriteStringToFile(ApplicationDirectory / "Config.ini", "Secret");
						CFile::fs_SetAttributes(ApplicationDirectory / "Config.ini", EFileAttrib_UnixAttributesValid | c_PublicFile);
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating package")
			;

			auto AddResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-add", "--from-file", PackageDirectory, "--name", "PrivateDirectory", "--force-install"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding application")
			;
			DMibAssert(AddResult.m_ExitCode, ==, 0u);

			auto Attributes = co_await
				(
					g_Dispatch / [ApplicationDirectory]
					{
						return fg_CreateVector<EFileAttrib>
							(
								CFile::fs_GetAttributes(ApplicationDirectory / "Private") & EFileAttrib_AllUnixPermissions
								, CFile::fs_GetAttributes(ApplicationDirectory / "Private/Secret.txt") & EFileAttrib_AllUnixPermissions
								, CFile::fs_GetAttributes(ApplicationDirectory / "Config.ini") & EFileAttrib_AllUnixPermissions
							)
						;
					}
				)
				.f_Timeout(g_Timeout, "Timed out reading application files")
			;
			DMibExpect(Attributes[0], ==, c_Private);
			DMibExpect(Attributes[1], ==, c_PrivateFile);
			DMibExpect(Attributes[2], ==, c_PrivateFile);

			auto RemoveResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-remove", "PrivateDirectory"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing application")
			;
			DMibExpect(RemoveResult.m_ExitCode, ==, 0u);

			{
				DMibTestPath("Archive");

				// Include a hard link and a directory without owner write access to verify extraction and move preserve the files. A
				// retained .home link also tests that staging cleanup leaves the package link's target intact.
				CStr PackageArchive = AppManagerTestHelper.f_RootDirectory() / "PrivateDirectoryPackage.tar";
				auto BlockingActorCheckout = fg_BlockingActor();
				co_await
					(
						g_Dispatch(BlockingActorCheckout) / [PackageDirectory, PackageArchive, ApplicationDirectory, BsdTar = AppManagerInfo.m_RootDirectory / "bin/bsdtar"]
						{
							CFile::fs_CreateHardLink(PackageDirectory / "Private/Secret.txt", PackageDirectory / "Private/Alias.txt");
							CFile::fs_CreateDirectory(PackageDirectory / "ReadOnly");
							CFile::fs_WriteStringToFile(PackageDirectory / "ReadOnly/Data.txt", "Data");
							CFile::fs_SetAttributes(PackageDirectory / "ReadOnly", EFileAttrib_UnixAttributesValid | c_ReadOnlyDirectory);
							CFile::fs_WriteStringToFile(PackageDirectory / "ReadOnly.ini", "ReadOnly");
							CFile::fs_SetAttributes(PackageDirectory / "ReadOnly.ini", EFileAttrib_UnixAttributesValid | c_ReadOnlyFile);
							CFile::fs_CreateDirectory(PackageDirectory / ".home/config");
							CFile::fs_CreateSymbolicLink("../../ReadOnly.ini", PackageDirectory / ".home/config/ReadOnly.ini", EFileAttrib_File, ESymbolicLinkFlag_None);
							CFile::fs_CreateDirectory(PackageDirectory / ".home/shared");
							CFile::fs_SetAttributes(PackageDirectory / ".home/shared", EFileAttrib_UnixAttributesValid | c_SharedDirectory);
							CProcessLaunch::fs_LaunchTool(BsdTar, {"-cf", PackageArchive, "-C", PackageDirectory, "."});
							CFile::fs_SetAttributes(PackageDirectory / "ReadOnly", EFileAttrib_UnixAttributesValid | c_PublicDirectory);

							CFile::fs_CreateDirectory(ApplicationDirectory / ".home");
							CFile::fs_CreateSymbolicLink("../Private", ApplicationDirectory / ".home/config", EFileAttrib_Directory, ESymbolicLinkFlag_None);
							CFile::fs_CreateDirectory(ApplicationDirectory / "Private");
							CFile::fs_SetAttributes(ApplicationDirectory / "Private", EFileAttrib_UnixAttributesValid | c_PublicDirectory);
							CFile::fs_WriteStringToFile(ApplicationDirectory / "Config.ini", "Secret");
							CFile::fs_SetAttributes(ApplicationDirectory / "Config.ini", EFileAttrib_UnixAttributesValid | c_PublicFile);
						}
					)
					.f_Timeout(g_Timeout, "Timed out creating archive package")
				;

				auto ArchiveAddResult = co_await AppManagerTestHelper.f_LaunchSimple
					(
						AppManagerInfo.m_RootDirectory / "AppManager"
						, {"--application-add", "--from-file", PackageArchive, "--name", "PrivateDirectory", "--force-install"}
						, AppManagerInfo.m_RootDirectory
					)
					.f_Timeout(g_Timeout, "Timed out adding application")
				;
				DMibAssert(ArchiveAddResult.m_ExitCode, ==, 0u);

				auto [ArchiveAttributes, bKeptConfigLink, bHardLinked, ReadOnlyData] = co_await
					(
						g_Dispatch(BlockingActorCheckout) / [ApplicationDirectory]() -> TCTuple<TCVector<EFileAttrib>, bool, bool, CStr>
						{
							return
								{
									fg_CreateVector<EFileAttrib>
									(
										CFile::fs_GetAttributes(ApplicationDirectory / "Private") & EFileAttrib_AllUnixPermissions
										, CFile::fs_GetAttributes(ApplicationDirectory / "Private/Secret.txt") & EFileAttrib_AllUnixPermissions
										, CFile::fs_GetAttributes(ApplicationDirectory / "Config.ini") & EFileAttrib_AllUnixPermissions
										, CFile::fs_GetAttributes(ApplicationDirectory / "ReadOnly") & EFileAttrib_AllUnixPermissions
										, CFile::fs_GetAttributes(ApplicationDirectory / "ReadOnly.ini") & EFileAttrib_AllUnixPermissions
										, CFile::fs_GetAttributes(ApplicationDirectory / ".home/shared") & EFileAttrib_AllUnixPermissions
									)
									, CFile::fs_FileExists(ApplicationDirectory / ".home/config", EFileAttrib_Link)
									, CFile::fs_GetUniqueIdentifier(ApplicationDirectory / "Private/Secret.txt") == CFile::fs_GetUniqueIdentifier(ApplicationDirectory / "Private/Alias.txt")
									, CFile::fs_ReadStringFromFile(ApplicationDirectory / "ReadOnly/Data.txt")
								}
							;
						}
					)
					.f_Timeout(g_Timeout, "Timed out reading application files")
				;
				DMibExpect(ArchiveAttributes[0], ==, c_Private);
				DMibExpect(ArchiveAttributes[1], ==, c_PrivateFile);
				DMibExpect(ArchiveAttributes[2], ==, c_PrivateFile);
				DMibExpect(ArchiveAttributes[3], ==, c_PublicDirectory);
				DMibExpect(ArchiveAttributes[4], ==, c_ReadOnlyFile);

				// Archive extraction can apply the umask when running without root.
				if (geteuid() == 0)
					DMibExpect(ArchiveAttributes[5], ==, c_SharedDirectory);
				DMibExpectTrue(bKeptConfigLink);
				DMibExpectTrue(bHardLinked);
				DMibExpect(ReadOnlyData, ==, "Data");

				auto ArchiveRemoveResult = co_await AppManagerTestHelper.f_LaunchSimple
					(
						AppManagerInfo.m_RootDirectory / "AppManager"
						, {"--application-remove", "PrivateDirectory"}
						, AppManagerInfo.m_RootDirectory
					)
					.f_Timeout(g_Timeout, "Timed out removing application")
				;
				DMibExpect(ArchiveRemoveResult.m_ExitCode, ==, 0u);
			}
		}
#endif

		{
			DMibTestPath("Host Update Deletes Files Of Previous Update");

			CStr PackagesDirectory = AppManagerTestHelper.f_RootDirectory() / "UpdatedFilesPackages";
			CStr ApplicationDirectory = AppManagerInfo.m_RootDirectory / "App/UpdatedFiles";

			co_await
				(
					g_Dispatch / [PackagesDirectory]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						for (auto &Version : {CStr("1.0.0"), CStr("1.0.1"), CStr("1.0.2")})
						{
							CStr PackageDirectory = PackagesDirectory / Version;

							CEJsonSorted VersionInfo;
							VersionInfo["Application"] = "UpdatedFiles";
							VersionInfo["Version"] = "master/{}"_f << Version;
							VersionInfo["Platform"] = "TestPlatform";

							if (Version == "1.0.0")
								VersionInfo["ExtraInfo"]["OSDependencies"]["NoSuchOS"] = _["curl"];
							else
								VersionInfo["ExtraInfo"]["Backup"]["IncludeWildcards"]["Data/^*"] = nullptr;

							CFile::fs_CreateDirectory(PackageDirectory);
							CFile::fs_WriteStringToFile(PackageDirectory / "UpdatedFilesVersionInfo.json", VersionInfo.f_ToString());
							CFile::fs_WriteStringToFile(PackageDirectory / "Data.txt", Version);
						}

						CFile::fs_WriteStringToFile(PackagesDirectory / "1.0.1/Extra.txt", "Only in 1.0.1");
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating packages")
			;

			auto AddResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-add", "--from-file", PackagesDirectory / "1.0.0", "--name", "UpdatedFiles"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding application")
			;
			DMibAssert(AddResult.m_ExitCode, ==, 0u);

			for (auto &Version : {CStr("1.0.1"), CStr("1.0.2")})
			{
				DMibTestPath(Version);

				auto UpdateResult = co_await AppManagerTestHelper.f_LaunchSimple
					(
						AppManagerInfo.m_RootDirectory / "AppManager"
						, {"--application-update-from-file", "--name", "UpdatedFiles", PackagesDirectory / Version}
						, AppManagerInfo.m_RootDirectory
					)
					.f_Timeout(g_Timeout, "Timed out updating application")
				;
				DMibAssert(UpdateResult.m_ExitCode, ==, 0u);
			}

			auto [Data, bExtraExists] = co_await
				(
					g_Dispatch / [ApplicationDirectory]()
					{
						return fg_Tuple(CFile::fs_ReadStringFromFile(ApplicationDirectory / "Data.txt"), CFile::fs_FileExists(ApplicationDirectory / "Extra.txt"));
					}
				)
				.f_Timeout(g_Timeout, "Timed out reading application files")
			;
			DMibExpect(Data, ==, "1.0.2");
			DMibExpectFalse(bExtraExists);

			{
				DMibTestPath("Same Version Keeps Installed Time");

				auto InstalledBefore = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
				auto pBefore = InstalledBefore.f_FindEqual("UpdatedFiles");
				DMibAssertTrue(pBefore != nullptr);

				DMibExpectTrue(pBefore->m_OSDependencies.f_IsEmpty());
				DMibExpectTrue(pBefore->m_Backup_IncludeWildcards.f_FindEqual("Data/^*") == nullptr);
				NTime::CTime InstalledTime = pBefore->m_VersionInfo.m_Time;
				DMibAssertTrue(InstalledTime.f_IsValid());

				co_await
					(
						g_Dispatch / [VersionInfoFile = PackagesDirectory / "1.0.2/UpdatedFilesVersionInfo.json", InstalledTime]
						{
							CFile::fs_SetWriteTime(VersionInfoFile, InstalledTime + NTime::CTimeSpanConvert::fs_CreateSpanFromSeconds(60.0));

#ifndef DPlatformFamily_Windows
							// Include a dangling link to exercise metadata reads when a package link's target is unavailable.
							CFile::fs_CreateSymbolicLink("/MalterlibTestMissingTarget", CFile::fs_GetPath(VersionInfoFile) / "MissingTarget", EFileAttrib_File, ESymbolicLinkFlag_None);
#endif
						}
					)
					.f_Timeout(g_Timeout, "Timed out changing package time")
				;

				auto UpdateResult = co_await AppManagerTestHelper.f_LaunchSimple
					(
						AppManagerInfo.m_RootDirectory / "AppManager"
						, {"--application-update-from-file", "--name", "UpdatedFiles", PackagesDirectory / "1.0.2"}
						, AppManagerInfo.m_RootDirectory
					)
					.f_Timeout(g_Timeout, "Timed out updating application")
				;
				DMibAssert(UpdateResult.m_ExitCode, ==, 0u);

				auto InstalledAfter = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
				auto pAfter = InstalledAfter.f_FindEqual("UpdatedFiles");
				DMibAssertTrue(pAfter != nullptr);
				DMibExpect(pAfter->m_VersionInfo.m_Time, ==, InstalledTime);
			}

			auto RemoveResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-remove", "UpdatedFiles"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing application")
			;
			DMibExpect(RemoveResult.m_ExitCode, ==, 0u);

			{
				DMibTestPath("Forced Install Keeps Environment Storage From Updates");

				// Keep VM image and environment storage left by a removed parent, including during later forced installation and updates.
				CStr KeptDisk = ApplicationDirectory / ".Environment/KeptEnvironment/DataDisk.img";
				CStr KeptImage = ApplicationDirectory / ".VMImages/KeptImage/Disk.img";
				CStr KeptChildDisk = ApplicationDirectory / "RemovedChild/.Environment/KeptEnvironment/DataDisk.img";

				// A shared prefix does not reserve a path. .Environment.toml is a package file.
				CStr PackageFile = ".Environment.toml";
				co_await
					(
						g_Dispatch / [KeptDisk, KeptImage, KeptChildDisk, PackageFilePath = PackagesDirectory / "1.0.1" / PackageFile, ApplicationDirectory]
						{
							CFile::fs_CreateDirectory(CFile::fs_GetPath(KeptDisk));
							CFile::fs_WriteStringToFile(KeptDisk, "Kept environment data");
							CFile::fs_CreateDirectory(CFile::fs_GetPath(KeptImage));
							CFile::fs_WriteStringToFile(KeptImage, "Kept image");
							CFile::fs_CreateDirectory(CFile::fs_GetPath(KeptChildDisk));
							CFile::fs_WriteStringToFile(KeptChildDisk, "Kept environment data of a child");
							CFile::fs_WriteStringToFile(PackageFilePath, "Only in 1.0.1");

							// A package must not replace the storage of a child either
							CStr CollidingPath = CFile::fs_GetPath(PackageFilePath) / KeptChildDisk.f_Extract(ApplicationDirectory.f_GetLen() + 1);
							CFile::fs_CreateDirectory(CFile::fs_GetPath(CollidingPath));
							CFile::fs_WriteStringToFile(CollidingPath, "From the package");

#ifndef DPlatformFamily_Windows
							CFile::fs_CreateSymbolicLink("Data.txt", CFile::fs_GetPath(PackageFilePath) / "Selected", EFileAttrib_File, ESymbolicLinkFlag_None);
							CFile::fs_WriteStringToFile(ApplicationDirectory / "Kept.txt", "Kept");
							CFile::fs_CreateSymbolicLink("Kept.txt", ApplicationDirectory / "Selected", EFileAttrib_File, ESymbolicLinkFlag_None);
#endif
						}
					)
					.f_Timeout(g_Timeout, "Timed out creating environment storage")
				;

				auto ForcedAddResult = co_await AppManagerTestHelper.f_LaunchSimple
					(
						AppManagerInfo.m_RootDirectory / "AppManager"
						, {"--application-add", "--from-file", PackagesDirectory / "1.0.1", "--name", "UpdatedFiles", "--force-install"}
						, AppManagerInfo.m_RootDirectory
					)
					.f_Timeout(g_Timeout, "Timed out adding application")
				;
				DMibAssert(ForcedAddResult.m_ExitCode, ==, 0u);

				auto [bPackageFileInstalled, SelectedTarget] = co_await
					(
						g_Dispatch / [PackageFilePath = ApplicationDirectory / PackageFile, ApplicationDirectory]
						{
							CStr SelectedTarget;
#ifndef DPlatformFamily_Windows
							SelectedTarget = CFile::fs_ResolveSymbolicLink(ApplicationDirectory / "Selected");
#endif
							return fg_Tuple(CFile::fs_FileExists(PackageFilePath), SelectedTarget);
						}
					)
					.f_Timeout(g_Timeout, "Timed out reading application files")
				;
				DMibExpectTrue(bPackageFileInstalled);
#ifndef DPlatformFamily_Windows
				DMibExpect(SelectedTarget, ==, "Data.txt");
#endif

				auto UpdateResult = co_await AppManagerTestHelper.f_LaunchSimple
					(
						AppManagerInfo.m_RootDirectory / "AppManager"
						, {"--application-update-from-file", "--name", "UpdatedFiles", PackagesDirectory / "1.0.2"}
						, AppManagerInfo.m_RootDirectory
					)
					.f_Timeout(g_Timeout, "Timed out updating application")
				;
				DMibAssert(UpdateResult.m_ExitCode, ==, 0u);

				auto [bDiskKept, bImageKept, bChildDiskKept, bExtraExists, bPackageFileExists] = co_await
					(
						g_Dispatch / [KeptDisk, KeptImage, KeptChildDisk, ApplicationDirectory, PackageFile]()
						{
							return fg_Tuple
								(
									CFile::fs_FileExists(KeptDisk)
									, CFile::fs_FileExists(KeptImage)
									, CFile::fs_FileExists(KeptChildDisk) && CFile::fs_ReadStringFromFile(KeptChildDisk) == "Kept environment data of a child"
									, CFile::fs_FileExists(ApplicationDirectory / "Extra.txt")
									, CFile::fs_FileExists(ApplicationDirectory / PackageFile)
								)
							;
						}
					)
					.f_Timeout(g_Timeout, "Timed out reading application files")
				;
				DMibExpectTrue(bDiskKept);
				DMibExpectTrue(bImageKept);
				DMibExpectTrue(bChildDiskKept);
				DMibExpectFalse(bExtraExists);
				DMibExpectFalse(bPackageFileExists);

				auto ForcedRemoveResult = co_await AppManagerTestHelper.f_LaunchSimple
					(
						AppManagerInfo.m_RootDirectory / "AppManager"
						, {"--application-remove", "UpdatedFiles"}
						, AppManagerInfo.m_RootDirectory
					)
					.f_Timeout(g_Timeout, "Timed out removing application")
				;
				DMibExpect(ForcedRemoveResult.m_ExitCode, ==, 0u);
			}

			{
				DMibTestPath("Forced Install Keeps Retained Files In A Directory The Package Replaces");

				// Every fixture conflicts with the nonempty Config directory. The fixture with an Assets conflict also checks that preflight
				// leaves the separate Assets file intact.
				CStr KeptFile = ApplicationDirectory / "Config/Local.conf";
				CStr KeptAssets = ApplicationDirectory / "Assets";
				TCVector<CStr> Packages = {PackagesDirectory / "ConfigFile", PackagesDirectory / "ConfigFileAndAssetsDirectory"};
#ifndef DPlatformFamily_Windows
				Packages.f_Insert(PackagesDirectory / "ConfigLink");
#endif

				co_await
					(
						g_Dispatch / [KeptFile, KeptAssets, PackagesDirectory]
						{
							CFile::fs_CreateDirectory(CFile::fs_GetPath(KeptFile));
							CFile::fs_WriteStringToFile(KeptFile, "Kept");
							CFile::fs_WriteStringToFile(KeptAssets, "Kept");

							CEJsonSorted VersionInfo;
							VersionInfo["Application"] = "UpdatedFiles";
							VersionInfo["Version"] = "master/1.0.3";
							VersionInfo["Platform"] = "TestPlatform";

							CFile::fs_CreateDirectory(PackagesDirectory / "ConfigFile");
							CFile::fs_WriteStringToFile(PackagesDirectory / "ConfigFile/UpdatedFilesVersionInfo.json", VersionInfo.f_ToString());
							CFile::fs_WriteStringToFile(PackagesDirectory / "ConfigFile/Config", "Package");

							CFile::fs_CreateDirectory(PackagesDirectory / "ConfigFileAndAssetsDirectory/Assets");
							CFile::fs_WriteStringToFile(PackagesDirectory / "ConfigFileAndAssetsDirectory/UpdatedFilesVersionInfo.json", VersionInfo.f_ToString());
							CFile::fs_WriteStringToFile(PackagesDirectory / "ConfigFileAndAssetsDirectory/Config", "Package");
							CFile::fs_WriteStringToFile(PackagesDirectory / "ConfigFileAndAssetsDirectory/Assets/Image.txt", "Package");

#ifndef DPlatformFamily_Windows
							CFile::fs_CreateDirectory(PackagesDirectory / "ConfigLink/Defaults");
							CFile::fs_WriteStringToFile(PackagesDirectory / "ConfigLink/UpdatedFilesVersionInfo.json", VersionInfo.f_ToString());
							CFile::fs_WriteStringToFile(PackagesDirectory / "ConfigLink/Defaults/Local.conf", "Package");
							CFile::fs_CreateSymbolicLink("Defaults", PackagesDirectory / "ConfigLink/Config", EFileAttrib_Directory, ESymbolicLinkFlag_None);
#endif
						}
					)
					.f_Timeout(g_Timeout, "Timed out creating packages")
				;

				for (auto &Package : Packages)
				{
					DMibTestPath(CFile::fs_GetFile(Package));

					auto ForcedAddResult = co_await AppManagerTestHelper.f_LaunchSimple
						(
							AppManagerInfo.m_RootDirectory / "AppManager"
							, {"--application-add", "--from-file", Package, "--name", "UpdatedFiles", "--force-install"}
							, AppManagerInfo.m_RootDirectory
						)
						.f_Timeout(g_Timeout, "Timed out adding application")
					;
					DMibExpect(ForcedAddResult.m_ExitCode, !=, 0u);
					DMibExpectTrue(ForcedAddResult.f_GetCombinedOut().f_Find("where a directory with files exists") >= 0);

					auto KeptContents = co_await
						(
							g_Dispatch / [KeptFile, KeptAssets]() -> CStr
							{
								CStr Contents;
								for (auto &Path : {KeptFile, KeptAssets})
								{
									if (CFile::fs_FileExists(Path, EFileAttrib_File))
										Contents += CFile::fs_ReadStringFromFile(Path);
								}

								return Contents;
							}
						)
						.f_Timeout(g_Timeout, "Timed out reading application files")
					;
					DMibExpect(KeptContents, ==, "KeptKept");
				}
			}
		}

		{
			DMibTestPath("Retry Of Update Stopped After File Replacement");

			CStr TestDirectory = AppManagerTestHelper.f_RootDirectory() / "RetriedUpdate";
			CStr ScriptPath = TestDirectory / "PostUpdate.sh";
			CStr PreviousVersionsPath = TestDirectory / "PreviousVersions.txt";
			CStr ErrorScriptPath = TestDirectory / "OnError.sh";
			CStr ErrorScriptStartedPath = TestDirectory / "OnError.Started";
			CStr ErrorScriptReleasePath = TestDirectory / "OnError.Release";
			CStr ErrorScriptReleasedPath = TestDirectory / "OnError.Released";

			TCSharedPointer<CTestStateChanges> pChanges = fg_Construct();
			co_await AppManagerTestHelper.f_SignalFileChanges(pChanges, "OnError.Started");

			co_await
				(
					g_Dispatch / [TestDirectory, ScriptPath, PreviousVersionsPath, ErrorScriptPath, ErrorScriptStartedPath, ErrorScriptReleasePath, ErrorScriptReleasedPath]
					() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						for (auto &Version : {CStr("1.0.0"), CStr("1.0.1")})
						{
							CStr PackageDirectory = TestDirectory / Version;

							CEJsonSorted VersionInfo;
							VersionInfo["Application"] = "RetriedUpdate";
							VersionInfo["Version"] = "master/{}"_f << Version;
							VersionInfo["Platform"] = "TestPlatform";

							CFile::fs_CreateDirectory(PackageDirectory);
							CFile::fs_WriteStringToFile(PackageDirectory / "RetriedUpdateVersionInfo.json", VersionInfo.f_ToString());
						}

						// Fail after replacement so the retry has to migrate from the previous successful version.
						CFile::fs_WriteStringToFile
							(
								ScriptPath
								, "#!/bin/bash\n"
								"echo \"$MalterlibCloud_PreviousVersionID\" >> '{0}'\n"
								"if [ \"$MalterlibCloud_VersionID\" == 'master/1.0.1' ] && [ ! -f '{0}.Failed' ]; then\n"
								"	touch '{0}.Failed'\n"
								"	exit 1\n"
								"fi\n"_f
								<< PreviousVersionsPath
								, false
							)
						;

						// The error script opens the FIFO for reading and writing so it can signal readiness before the test releases it.
						CFile::fs_WriteStringToFile
							(
								ErrorScriptPath
								, "#!/bin/bash\n"
								"if [ -f '{0}' ]; then\n"
								"	exit 0\n"
								"fi\n"
								"mkfifo '{1}'\n"
								"exec 3<>'{1}'\n"
								"touch '{2}'\n"
								"read -t 600 -u 3 Line\n"_f
								<< ErrorScriptReleasedPath
								<< ErrorScriptReleasePath
								<< ErrorScriptStartedPath
								, false
							)
						;
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating packages")
			;

			TCSharedPointer<CStr> pNotifiedFailedVersion = fg_Construct();
			TCSharedPointer<TCOptional<bool>> pAddNotifiedFailure = fg_Construct();
			auto ChangeSubscription = co_await Interface.f_CallActor(&CAppManagerInterface::f_SubscribeChangeNotifications)
				(
					CAppManagerInterface::CSubscribeChangeNotifications
					{
						.m_fOnNotification = g_ActorFunctor / [pNotifiedFailedVersion, pAddNotifiedFailure, pChanges]
						(CAppManagerInterface::COnChangeNotificationParams _Params) -> TCFuture<void>
						{
							for (auto &Change : _Params.m_Changes)
							{
								if (Change.m_Application != "RetriedUpdate" || !Change.m_Change.f_IsOfType<CAppManagerInterface::CApplicationChange_AddOrChangeInfo>())
									continue;

								auto &Info = Change.m_Change.f_GetAsType<CAppManagerInterface::CApplicationChange_AddOrChangeInfo>().m_Info;
								*pNotifiedFailedVersion = CStr::fs_ToStr(Info.m_FailedVersion.m_VersionID);
								if (!*pAddNotifiedFailure)
									*pAddNotifiedFailure = Info.m_FailedVersion.f_IsValid();
							}
							pChanges->f_Changed();

							co_return {};
						}
						, .m_bWaitForNotification = false
					}
				)
				.f_Timeout(g_Timeout, "Timed out subscribing to application changes")
			;

			auto AddResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					,
					{
						"--application-add"
						, "--from-file"
						, TestDirectory / "1.0.0"
						, "--name"
						, "RetriedUpdate"
						, "--update-script-post-update"
						, ScriptPath
						, "--update-script-on-error"
						, ErrorScriptPath
					}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding application")
			;
			DMibAssert(AddResult.m_ExitCode, ==, 0u);

			{
				DMibTestPath("Add Notifies No Failure");

				co_await pChanges->f_WaitFor
					(
						"the change notification of the added application"
						, g_Timeout
						, [&]
						{
							return (bool)*pAddNotifiedFailure;
						}
					)
				;

				DMibAssertTrue((bool)*pAddNotifiedFailure);
				DMibExpectFalse(**pAddNotifiedFailure);
			}

			auto fUpdate = [&]() -> TCUnsafeFuture<uint32>
				{
					auto Result = co_await AppManagerTestHelper.f_LaunchSimple
						(
							AppManagerInfo.m_RootDirectory / "AppManager"
							, {"--application-update-from-file", "--name", "RetriedUpdate", TestDirectory / "1.0.1"}
							, AppManagerInfo.m_RootDirectory
						)
						.f_Timeout(g_Timeout, "Timed out updating application")
					;
					co_return Result.m_ExitCode;
				}
			;

			auto StoppedUpdate = fUpdate();

			{
				DMibTestPath("Failure Shown While The Error Script Runs");

				NTime::CStopwatch Stopwatch{true};
				bool bErrorScriptStarted = false;
				while (true)
				{
					umint Generation = pChanges->m_Generation;
					bErrorScriptStarted = co_await
						(
							g_Dispatch / [ErrorScriptStartedPath]()
							{
								return CFile::fs_FileExists(ErrorScriptStartedPath);
							}
						)
					;
					if (bErrorScriptStarted || !co_await pChanges->f_WaitForChange(Generation, g_Timeout - Stopwatch.f_GetTime()))
						break;
				}
				DMibAssertTrue(bErrorScriptStarted);

				CStr FailedVersion;
				Stopwatch.f_Start();
				while (true)
				{
					umint Generation = pChanges->m_Generation;
					auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
					if (auto pInstalled = Installed.f_FindEqual("RetriedUpdate"))
						FailedVersion = CStr::fs_ToStr(pInstalled->m_FailedVersion.m_VersionID);

					if (FailedVersion == "master/1.0.1" || !co_await pChanges->f_WaitForChange(Generation, fp64(30.0) - Stopwatch.f_GetTime()))
						break;
				}
				DMibExpect(FailedVersion, ==, "master/1.0.1");
			}

			// Bash can open the FIFO for reading and writing even if AppManager has stopped the reader. CFile attempts file locking.
			auto ReleaseResult = co_await CProcessLaunchActor::fs_LaunchSimple
				(
					CProcessLaunchActor::CSimpleLaunch
					(
						CProcessLaunch::fs_GetBashPath()
						, {"-c", "touch '{}' && echo 1<> '{}'"_f << ErrorScriptReleasedPath << ErrorScriptReleasePath}
						, TestDirectory
						, CProcessLaunchActor::ESimpleLaunchFlag_None
					)
				)
				.f_Timeout(g_Timeout, "Timed out releasing the error script")
			;
			DMibAssert(ReleaseResult.m_ExitCode, ==, 0u);

			uint32 StoppedUpdateExitCode = co_await fg_Move(StoppedUpdate);
			DMibExpect(StoppedUpdateExitCode, !=, 0u);

			{
				auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
				auto pInstalled = Installed.f_FindEqual("RetriedUpdate");
				DMibAssertTrue(pInstalled != nullptr);
				DMibExpect(CStr::fs_ToStr(pInstalled->m_FailedVersion.m_VersionID), ==, "master/1.0.1");
			}

			{
				DMibTestPath("Change Notification Of Failure");

				co_await pChanges->f_WaitFor
					(
						"the change notification of the failure"
						, g_Timeout
						, [&]
						{
							return *pNotifiedFailedVersion == "master/1.0.1";
						}
					)
				;

				DMibExpect(*pNotifiedFailedVersion, ==, "master/1.0.1");
			}

			co_await ChangeSubscription->f_Destroy();

			uint32 RetriedUpdateExitCode = co_await fUpdate();
			DMibExpect(RetriedUpdateExitCode, ==, 0u);

			CStr PreviousVersions = co_await
				(
					g_Dispatch / [PreviousVersionsPath]()
					{
						return CFile::fs_ReadStringFromFile(PreviousVersionsPath);
					}
				)
				.f_Timeout(g_Timeout, "Timed out reading previous versions")
			;
			DMibExpect
				(
					PreviousVersions
					, ==
					, "master/1.0.0\n"
					"master/1.0.0\n"
				)
			;

			auto RemoveResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-remove", "RetriedUpdate"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing application")
			;
			DMibExpect(RemoveResult.m_ExitCode, ==, 0u);
		}

		{
			DMibTestPath("VM Image Differing In Case");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_VM;
			Settings.m_VMImage = CStr("SharedImage");
			Settings.m_AutoStart = false;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("VMEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			Settings.m_VMImage = CStr("sharedimage");
			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("VMEnvCase", Settings).f_Timeout(g_Timeout, "Timed out adding environment").f_Wrap();
			DMibExpectFalse(Result);
			if (!Result)
				DMibExpectTrue(Result.f_GetExceptionStr().f_Find("is used by environment 'VMEnv'") >= 0);

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRemove)("VMEnv").f_Timeout(g_Timeout, "Timed out removing environment");
		}

		{
			DMibTestPath("Application Name Differing In Case In Environment Storage");

			CAppManagerInterface::CEnvironmentSettings EnvironmentSettings;
			EnvironmentSettings.m_Type = CAppManagerInterface::EEnvironmentType_VM;
			EnvironmentSettings.m_VMImage = CStr("CaseImage");
			EnvironmentSettings.m_AutoStart = false;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("CaseVMEnv", EnvironmentSettings).f_Timeout(g_Timeout, "Timed out adding environment");

			CAppManagerInterface::CApplicationAdd Add;
			CAppManagerInterface::CApplicationSettings Settings;
			Settings.m_LaunchEnvironment = CStr("CaseVMEnv");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_Add)("CaseApp", Add, Settings).f_Timeout(g_Timeout, "Timed out adding application");

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_Add)("caseapp", Add, Settings).f_Timeout(g_Timeout, "Timed out adding application").f_Wrap();
			DMibExpectFalse(Result);
			if (!Result)
				DMibExpectTrue(Result.f_GetExceptionStr().f_Find("would share the environment storage of application 'CaseApp'") >= 0);
		}

		{
			DMibTestPath("Encryption Storage In Environment Storage");

			CAppManagerInterface::CApplicationAdd Add;
			Add.m_EncryptionStorage = "/dev/null";

			CAppManagerInterface::CApplicationSettings Settings;
			Settings.m_LaunchEnvironment = CStr("CaseVMEnv");

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_Add)("EncryptedApp", Add, Settings).f_Timeout(g_Timeout, "Timed out adding application").f_Wrap();
			DMibExpectFalse(Result);
			if (!Result)
				DMibExpectTrue(Result.f_GetExceptionStr().f_Find("Remove the application's encryption setting to use environment-managed storage in 'CaseVMEnv'.") >= 0);

			auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
			DMibExpectTrue(Installed.f_FindEqual("EncryptedApp") == nullptr);
		}

		{
			DMibTestPath("Remove Deleting Application Data");

			auto Result = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-remove", "--delete-application-data", "CaseApp"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing application")
			;

			DMibExpect(Result.m_ExitCode, !=, 0u);
			DMibExpectTrue(Result.f_GetCombinedOut().f_Find("Failed to remove the application storage in the environment") >= 0);

			auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
			DMibExpectTrue(Installed.f_FindEqual("CaseApp") != nullptr);
		}

		{
			DMibTestPath("Remove Keeping Application Data");

			CStr Output = co_await AppManagerTestHelper.f_LaunchTool(AppManagerInfo.m_RootDirectory / "AppManager", {"--application-remove", "CaseApp"}, AppManagerInfo.m_RootDirectory)
				.f_Timeout(g_Timeout, "Timed out removing application")
			;

			DMibExpectTrue(Output.f_Find("Kept the files of application 'CaseApp' in environment 'CaseVMEnv'") >= 0);

			auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
			DMibExpectTrue(Installed.f_FindEqual("CaseApp") == nullptr);
		}

		{
			DMibTestPath("Remove With Settings Keeping Application Data");

			CAppManagerInterface::CApplicationAdd Add;
			CAppManagerInterface::CApplicationSettings Settings;
			Settings.m_LaunchEnvironment = CStr("CaseVMEnv");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_Add)("KeptApp", Add, Settings).f_Timeout(g_Timeout, "Timed out adding application");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_Remove)("KeptApp", CAppManagerInterface::CApplicationRemove()).f_Timeout(g_Timeout, "Timed out removing application");

			auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
			DMibExpectTrue(Installed.f_FindEqual("KeptApp") == nullptr);
		}

		{
			DMibTestPath("Concurrent Adds Sharing Environment Storage");

			CAppManagerInterface::CApplicationAdd Add;
			CAppManagerInterface::CApplicationSettings Settings;
			Settings.m_LaunchEnvironment = CStr("CaseVMEnv");

			auto [SameNameFirst, SameNameSecond, OtherCase] = co_await
				(
					Interface.f_CallActor(&CAppManagerInterface::f_Add)("RaceApp", Add, Settings).f_Timeout(g_Timeout, "Timed out adding application")
					+ Interface.f_CallActor(&CAppManagerInterface::f_Add)("RaceApp", Add, Settings).f_Timeout(g_Timeout, "Timed out adding application")
					+ Interface.f_CallActor(&CAppManagerInterface::f_Add)("raceapp", Add, Settings).f_Timeout(g_Timeout, "Timed out adding application")
				)
				.f_Wrap()
			;

			umint nAdded = 0;
			for (auto *pResult : {&SameNameFirst, &SameNameSecond, &OtherCase})
			{
				if (*pResult)
					++nAdded;
			}

			DMibExpect(nAdded, ==, 1u);

			auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
			DMibExpect(umint(Installed.f_FindEqual("RaceApp") != nullptr) + umint(Installed.f_FindEqual("raceapp") != nullptr), ==, 1u);
		}

		{
			DMibTestPath("Remove Deleting VM Data");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_VM;
			Settings.m_VMImage = CStr("DeleteImage");
			Settings.m_AutoStart = false;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("DeleteVMEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			CStr StorageDirectory = AppManagerInfo.m_RootDirectory / ".Environment/DeleteVMEnv";
			co_await
				(
					g_Dispatch / [StorageDirectory]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CFile::fs_CreateDirectory(StorageDirectory);
						CFile::fs_WriteStringToFile(StorageDirectory / "DataDisk.img", "Data");
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating the data disk")
			;

			co_await AppManagerTestHelper.f_LaunchTool
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--environment-remove", "--name", "DeleteVMEnv", "--delete-application-data"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing environment")
			;

			DMibExpectFalse(CFile::fs_FileExists(StorageDirectory / "DataDisk.img"));
			DMibExpectFalse(CFile::fs_FileExists(StorageDirectory));

			auto Environments = co_await fGetEnvironments();
			DMibExpectTrue(Environments.f_FindEqual("DeleteVMEnv") == nullptr);
		}

		{
			DMibTestPath("Remove Keeping Environment Data");

			CStr Output = co_await AppManagerTestHelper.f_LaunchTool
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--environment-remove", "--name", "ContainerEnv"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing environment")
			;

			DMibExpectTrue(Output.f_Find("Kept the application data of environment 'ContainerEnv'") >= 0);

			auto Environments = co_await fGetEnvironments();
			DMibExpectTrue(Environments.f_FindEqual("ContainerEnv") == nullptr);
		}

		co_return {};
	};

	DMibTestSuite("Agent Distributions") -> TCFuture<void>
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

		CAppManagerTestHelper AppManagerTestHelper("AppManagerEnvironmentAgentTests", Options, g_Timeout);

		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(1);

		auto &AppManagerInfo = *AppManagerTestHelper.m_pState->m_AppManagerInfos.f_FindAny();
		auto &Interface = AppManagerInfo.m_Interface;

		{
			DMibTestPath("Agent Package For Another Platform");

			CStr PackageDirectory = AppManagerTestHelper.f_RootDirectory() / "WrongPlatformAgent";

			co_await
				(
					g_Dispatch / [PackageDirectory]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "AppManager";
						VersionInfo["Version"] = "master/1.0.0";
						VersionInfo["Platform"] = "Linux-s390x";

						CFile::fs_CreateDirectory(PackageDirectory);
						CFile::fs_WriteStringToFile(PackageDirectory / "AppManagerVersionInfo.json", VersionInfo.f_ToString());
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating agent package")
			;

			auto Result = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-enable-self-update", "--from-file", "--agent-platforms", "[\"Linux-ppc64le={}\"]"_f << PackageDirectory, PackageDirectory}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out enabling self update")
			;

			DMibExpect(Result.m_ExitCode, !=, 0u);
			DMibExpectTrue(Result.f_GetCombinedOut().f_Find("for agent platform 'Linux-ppc64le' declares platform 'Linux-s390x'") >= 0);

			CStr NoVersionInfoDirectory = AppManagerTestHelper.f_RootDirectory() / "NoVersionInfoAgent";
			auto BlockingActorCheckout = fg_BlockingActor();
			co_await
				(
					g_Dispatch(BlockingActorCheckout) / [NoVersionInfoDirectory]
					{
						CFile::fs_CreateDirectory(NoVersionInfoDirectory);
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating agent package")
			;

			auto NoVersionInfoResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-enable-self-update", "--from-file", "--agent-platforms", "[\"Linux-ppc64le={}\"]"_f << NoVersionInfoDirectory, PackageDirectory}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out enabling self update")
			;

			DMibExpect(NoVersionInfoResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(NoVersionInfoResult.f_GetCombinedOut().f_Find("for agent platform 'Linux-ppc64le'") >= 0);
			DMibExpectTrue(NoVersionInfoResult.f_GetCombinedOut().f_Find("has no VersionInfo.json") >= 0);

			auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
			DMibExpectTrue(Installed.f_FindEqual("SelfUpdate.Linux-ppc64le") == nullptr);
			DMibExpectTrue(Installed.f_FindEqual("SelfUpdate.Linux-s390x") == nullptr);
		}

		{
			DMibTestPath("Agent Update For Another Platform");

			CStr AgentDirectory = AppManagerTestHelper.f_RootDirectory() / "OtherPlatformAgent";
			CStr WrongPlatformDirectory = AppManagerTestHelper.f_RootDirectory() / "WrongPlatformAgent";

			co_await
				(
					g_Dispatch / [AgentDirectory]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "AppManager";
						VersionInfo["Version"] = "master/1.0.0";
						VersionInfo["Platform"] = "Linux-riscv64";

						CFile::fs_CreateDirectory(AgentDirectory);
						CFile::fs_WriteStringToFile(AgentDirectory / "AppManagerVersionInfo.json", VersionInfo.f_ToString());
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating agent package")
			;

			auto AddResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-enable-self-update", "--from-file", AgentDirectory}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out enabling self update")
			;
			DMibAssert(AddResult.m_ExitCode, ==, 0u);

			auto AddAgainResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-enable-self-update", "--from-file", "--agent-platforms", "[\"Linux-riscv64={}\"]"_f << AgentDirectory, AgentDirectory}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out enabling self update")
			;
			DMibExpect(AddAgainResult.m_ExitCode, ==, 0u);
			DMibExpectTrue(AddAgainResult.f_GetCombinedOut().f_Find("Application 'SelfUpdate.Linux-riscv64' is already installed") >= 0);

			auto AddPackageAgainResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-enable-self-update", "--from-file", AgentDirectory}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out enabling self update")
			;
			DMibExpect(AddPackageAgainResult.m_ExitCode, ==, 0u);
			DMibExpectTrue(AddPackageAgainResult.f_GetCombinedOut().f_Find("Application 'SelfUpdate.Linux-riscv64' is already installed") >= 0);

			auto UpdateResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-update-from-file", "--name", "SelfUpdate.Linux-riscv64", WrongPlatformDirectory}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out updating agent application")
			;
			DMibExpect(UpdateResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(UpdateResult.f_GetCombinedOut().f_Find("provides the agent for platform 'Linux-riscv64'") >= 0);

			auto VersionManagerUpdateResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-update", "--name", "SelfUpdate.Linux-riscv64", "--platform", "Linux-x64"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out updating agent application")
			;
			DMibExpect(VersionManagerUpdateResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(VersionManagerUpdateResult.f_GetCombinedOut().f_Find("provides the agent for platform 'Linux-riscv64'") >= 0);

			CStr OtherApplicationDirectory = AppManagerTestHelper.f_RootDirectory() / "OtherApplicationAgent";

			co_await
				(
					g_Dispatch / [OtherApplicationDirectory]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "OtherApplication";
						VersionInfo["Version"] = "master/2.0.0";
						VersionInfo["Platform"] = "Linux-riscv64";

						CFile::fs_CreateDirectory(OtherApplicationDirectory);
						CFile::fs_WriteStringToFile(OtherApplicationDirectory / "OtherApplicationVersionInfo.json", VersionInfo.f_ToString());
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating package")
			;

			auto OtherApplicationResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-update-from-file", "--name", "SelfUpdate.Linux-riscv64", OtherApplicationDirectory}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out updating agent application")
			;
			DMibExpect(OtherApplicationResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(OtherApplicationResult.f_GetCombinedOut().f_Find("The package is for application 'OtherApplication'") >= 0);

			CStr OtherApplicationArchive = AppManagerTestHelper.f_RootDirectory() / "OtherApplicationAgent.tar";

			// Dispatch archive creation off the test actor so the timeout can end the wait.
			auto BlockingActorCheckout = fg_BlockingActor();
			co_await
				(
					g_Dispatch(BlockingActorCheckout) / [OtherApplicationDirectory, OtherApplicationArchive, BsdTar = AppManagerInfo.m_RootDirectory / "bin/bsdtar"]()
					{
						CProcessLaunch::fs_LaunchTool(BsdTar, {"-cf", OtherApplicationArchive, "-C", OtherApplicationDirectory, "."});
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating archive package")
			;

			auto ArchiveResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-update-from-file", "--name", "SelfUpdate.Linux-riscv64", OtherApplicationArchive}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out updating agent application")
			;
			DMibExpect(ArchiveResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(ArchiveResult.f_GetCombinedOut().f_Find("The package is for application 'OtherApplication'") >= 0);

			CStr NoVersionInfoDirectory = AppManagerTestHelper.f_RootDirectory() / "NoVersionInfoAgentUpdate";
			co_await
				(
					g_Dispatch(BlockingActorCheckout) / [NoVersionInfoDirectory]
					{
						CFile::fs_CreateDirectory(NoVersionInfoDirectory);
						CFile::fs_WriteStringToFile(NoVersionInfoDirectory / "AppManager", "Not an agent");
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating package")
			;

			auto NoVersionInfoResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-update-from-file", "--name", "SelfUpdate.Linux-riscv64", NoVersionInfoDirectory}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out updating agent application")
			;
			DMibExpect(NoVersionInfoResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(NoVersionInfoResult.f_GetCombinedOut().f_Find("Failed to read the package's version metadata") >= 0);

			auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
			auto pAgent = Installed.f_FindEqual("SelfUpdate.Linux-riscv64");
			DMibAssertTrue(pAgent != nullptr);
			DMibExpect(pAgent->m_Version.m_Platform, ==, "Linux-riscv64");

			auto RemoveResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-remove", "SelfUpdate.Linux-riscv64"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing agent application")
			;
			DMibExpect(RemoveResult.m_ExitCode, ==, 0u);
		}

		{
			DMibTestPath("Agent Application Name Taken");

			CStr OrdinaryDirectory = AppManagerTestHelper.f_RootDirectory() / "OrdinaryAgentName";
			CStr AgentDirectory = AppManagerTestHelper.f_RootDirectory() / "TakenNameAgent";

			co_await
				(
					g_Dispatch / [OrdinaryDirectory, AgentDirectory, HostPlatform = AppManagerTestHelper.m_pState->m_PackageInfo.m_VersionID.m_Platform]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted OrdinaryVersionInfo;
						OrdinaryVersionInfo["Application"] = "OrdinaryAgentName";
						OrdinaryVersionInfo["Version"] = "master/1.0.0";
						OrdinaryVersionInfo["Platform"] = HostPlatform;

						CFile::fs_CreateDirectory(OrdinaryDirectory);
						CFile::fs_WriteStringToFile(OrdinaryDirectory / "Data.txt", "Ordinary");
						CFile::fs_WriteStringToFile(OrdinaryDirectory / "OrdinaryAgentNameVersionInfo.json", OrdinaryVersionInfo.f_ToString());

						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "AppManager";
						VersionInfo["Version"] = "master/1.0.0";
						VersionInfo["Platform"] = "Linux-mips64";

						CFile::fs_CreateDirectory(AgentDirectory);
						CFile::fs_WriteStringToFile(AgentDirectory / "AppManagerVersionInfo.json", VersionInfo.f_ToString());
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating packages")
			;

			auto AddResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-add", "--from-file", OrdinaryDirectory, "--name", "SelfUpdate.Linux-mips64"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding application")
			;
			DMibAssert(AddResult.m_ExitCode, ==, 0u);

			auto EnableResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-enable-self-update", "--from-file", "--agent-platforms", "[\"Linux-mips64={}\"]"_f << AgentDirectory, AgentDirectory}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out enabling self update")
			;
			DMibExpect(EnableResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(EnableResult.f_GetCombinedOut().f_Find("isn't the agent distribution for platform 'Linux-mips64'") >= 0);

			auto RemoveResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-remove", "SelfUpdate.Linux-mips64"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing application")
			;
			DMibExpect(RemoveResult.m_ExitCode, ==, 0u);

			CStr HostNameAgentDirectory = AppManagerTestHelper.f_RootDirectory() / "HostNameTakenAgent";
			auto BlockingActorCheckout = fg_BlockingActor();
			co_await
				(
					g_Dispatch(BlockingActorCheckout) / [HostNameAgentDirectory]
					{
						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "AppManager";
						VersionInfo["Version"] = "master/1.0.0";
						VersionInfo["Platform"] = "Linux-ppc64le";

						CFile::fs_CreateDirectory(HostNameAgentDirectory);
						CFile::fs_WriteStringToFile(HostNameAgentDirectory / "AppManagerVersionInfo.json", VersionInfo.f_ToString());
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating package")
			;

			auto AddHostNameResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-add", "--from-file", OrdinaryDirectory, "--name", "SelfUpdate"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding application")
			;
			DMibAssert(AddHostNameResult.m_ExitCode, ==, 0u);

			auto EnableHostNameResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-enable-self-update", "--from-file", "--agent-platforms", "[\"Linux-ppc64le={}\"]"_f << HostNameAgentDirectory, OrdinaryDirectory}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out enabling self update")
			;
			DMibExpect(EnableHostNameResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(EnableHostNameResult.f_GetCombinedOut().f_Find("Application 'SelfUpdate' already exists and is not the self-update source") >= 0);

			for (auto &Name : {CStr("SelfUpdate"), CStr("SelfUpdate.Linux-ppc64le")})
			{
				DMibTestPath(Name);

				auto RemoveHostNameResult = co_await AppManagerTestHelper.f_LaunchSimple
					(
						AppManagerInfo.m_RootDirectory / "AppManager"
						, {"--application-remove", Name}
						, AppManagerInfo.m_RootDirectory
					)
					.f_Timeout(g_Timeout, "Timed out removing application")
				;
				DMibExpect(RemoveHostNameResult.m_ExitCode, ==, 0u);
			}
		}

#ifndef DPlatformFamily_Windows
		{
			DMibTestPath("Linked Non-Executable On Host");

			CStr PackageDirectory = AppManagerTestHelper.f_RootDirectory() / "LinkedNonExecutable";

			co_await
				(
					g_Dispatch / [PackageDirectory, HostPlatform = AppManagerTestHelper.m_pState->m_PackageInfo.m_VersionID.m_Platform]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "LinkedNonExecutable";
						VersionInfo["Version"] = "master/1.0.0";
						VersionInfo["Platform"] = HostPlatform;

						CFile::fs_CreateDirectory(PackageDirectory);
						CFile::fs_WriteStringToFile(PackageDirectory / "LinkedNonExecutableVersionInfo.json", VersionInfo.f_ToString());
						CFile::fs_WriteStringToFile(PackageDirectory / "Data.txt", "Not executable");
						CFile::fs_CreateSymbolicLink("Data.txt", PackageDirectory / "Executable", EFileAttrib_File, ESymbolicLinkFlag_None);
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating package")
			;

			auto Result = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-add", "--from-file", PackageDirectory, "--name", "LinkedNonExecutable", "--executable", "Executable"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding application")
			;

			DMibExpect(Result.m_ExitCode, !=, 0u);
			DMibExpectTrue(Result.f_GetCombinedOut().f_Find("does not exist or does not have the executable flag set") >= 0);

			auto Installed = co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
			DMibExpectTrue(Installed.f_FindEqual("LinkedNonExecutable") == nullptr);

			CAppManagerInterface::CEnvironmentSettings LocalSettings;
			LocalSettings.m_Type = CAppManagerInterface::EEnvironmentType_Local;
			LocalSettings.m_AutoStart = false;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("LinkedLocalEnv", LocalSettings).f_Timeout(g_Timeout, "Timed out adding environment");

			auto LocalResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-add", "--from-file", PackageDirectory, "--name", "LinkedNonExecutableLocal", "--executable", "Executable", "--launch-environment", "LinkedLocalEnv"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding application")
			;

			DMibExpect(LocalResult.m_ExitCode, !=, 0u);
			DMibExpectTrue(LocalResult.f_GetCombinedOut().f_Find("does not exist or does not have the executable flag set") >= 0);

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRemove)("LinkedLocalEnv").f_Timeout(g_Timeout, "Timed out removing environment");
		}
#endif

		co_return {};
	};

	DMibTestSuite("Local Launch") -> TCFuture<void>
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

		CAppManagerTestHelper AppManagerTestHelper("AppManagerEnvironmentLaunchTests", Options, g_Timeout);

		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		constexpr fp64 c_ShutdownTimeout = 4.0;
		AppManagerTestHelper.m_pState->m_ExtraAppManagerParams.f_Insert("--shutdown-timeout={}"_f << c_ShutdownTimeout);
		AppManagerTestHelper.m_pState->m_ExtraAppManagerParams.f_Insert("--relaunch-delay=1.0");

		co_await AppManagerTestHelper.f_Setup(1);

		auto &AppManagerInfo = *AppManagerTestHelper.m_pState->m_AppManagerInfos.f_FindAny();
		auto &Interface = AppManagerInfo.m_Interface;

		auto fGetEnvironments = [&]() -> TCUnsafeFuture<TCMap<CStr, CAppManagerInterface::CEnvironmentInfo>>
			{
				co_return co_await Interface.f_CallActor(&CAppManagerInterface::f_GetEnvironments)().f_Timeout(g_Timeout, "Timed out enumerating environments");
			}
		;

		auto fGetInstalled = [&]() -> TCUnsafeFuture<TCMap<CStr, CAppManagerInterface::CApplicationInfo>>
			{
				co_return co_await Interface.f_CallActor(&CAppManagerInterface::f_GetInstalled)().f_Timeout(g_Timeout, "Timed out enumerating applications");
			}
		;

		TCSharedPointer<CTestStateChanges> pChanges = fg_Construct();
		auto ChangeSubscription = co_await CAppManagerTestHelper::fs_SignalApplicationChanges(Interface, pChanges).f_Timeout(g_Timeout, "Timed out subscribing to application changes");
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

		auto fWaitForStatus = [&](TCFunction<bool (CStr const &_Status)> _fDone) -> TCUnsafeFuture<CStr>
			{
				CStr Status;
				NTime::CStopwatch Stopwatch{true};
				while (true)
				{
					umint Generation = pChanges->m_Generation;
					auto Installed = co_await fGetInstalled();
					if (auto pTestApp = Installed.f_FindEqual("TestApp"))
						Status = pTestApp->m_Status;

					if (_fDone(Status) || !co_await pChanges->f_WaitForChange(Generation, g_Timeout - Stopwatch.f_GetTime()))
						co_return Status;
				}
			}
		;
		auto fIsLaunched = [](CStr const &_Status)
			{
				return _Status == "Launched";
			}
		;

		{
			DMibTestPath("Initial Host Launch");

			auto Installed = co_await fGetInstalled();
			auto pTestApp = Installed.f_FindEqual("TestApp");
			DMibAssertTrue(pTestApp != nullptr);
			DMibExpect(pTestApp->m_Status, ==, "Launched");
		}

		{
			DMibTestPath("Install Agent Application");

			CStr AgentSourceDirectory = AppManagerTestHelper.f_RootDirectory() / "AgentSource";
			CStr AppManagerExecutable = AppManagerInfo.m_RootDirectory / "AppManager";
#ifdef DPlatformFamily_Windows
			AppManagerExecutable += ".exe";
#endif

			co_await
				(
					g_Dispatch / [AgentSourceDirectory, AppManagerExecutable, HostPlatform = AppManagerTestHelper.m_pState->m_PackageInfo.m_VersionID.m_Platform]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "AppManager";
						VersionInfo["Version"] = "master/1.0.0";
						VersionInfo["Platform"] = HostPlatform;

						CFile::fs_CreateDirectory(AgentSourceDirectory);
						CFile::fs_CopyFile(AppManagerExecutable, AgentSourceDirectory / CFile::fs_GetFile(AppManagerExecutable));
#ifdef DMibLLVMSanitizerRuntime
						if (CStr Runtime = CFile::fs_GetPath(AppManagerExecutable) / DMibLLVMSanitizerRuntime; CFile::fs_FileExists(Runtime, EFileAttrib_File))
							CFile::fs_CopyFile(Runtime, AgentSourceDirectory / DMibLLVMSanitizerRuntime);
#endif
						CFile::fs_WriteStringToFile(AgentSourceDirectory / "AppManagerVersionInfo.json", VersionInfo.f_ToString());
						CFile::fs_WriteStringToFile(AgentSourceDirectory / "NotAgentFile.txt", "Not an agent file");
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating agent source directory")
			;

			co_await AppManagerTestHelper.f_LaunchTool
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-add", "--from-file", AgentSourceDirectory, "--name", "Agent", "--settings-from-version-info=false"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding agent application")
			;
		}

		{
			DMibTestPath("Add Environment");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Local;
			Settings.m_AutoStart = false;
			Settings.m_AgentApplication = CStr("Agent");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("TestEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");
		}

		{
			DMibTestPath("Launch In Environment");

			CAppManagerInterface::CApplicationChangeSettings ChangeSettings;
			CAppManagerInterface::CApplicationSettings Settings;
			Settings.m_LaunchEnvironment = CStr("TestEnv");

			CAppManagerInterface::CApplicationSettings OverlappingSettings;
			OverlappingSettings.m_UpdateGroup = CStr("Overlapping");

			TCFuture<void> MoveFuture = Interface.f_CallActor(&CAppManagerInterface::f_ChangeSettings)("TestApp", ChangeSettings, Settings);
			TCFuture<void> OverlappingFuture = Interface.f_CallActor(&CAppManagerInterface::f_ChangeSettings)("TestApp", ChangeSettings, OverlappingSettings);

			co_await fg_Move(MoveFuture).f_Timeout(g_Timeout, "Timed out changing application settings");
			co_await fg_Move(OverlappingFuture).f_Timeout(g_Timeout, "Timed out changing application settings");

			auto Installed = co_await fGetInstalled();
			auto pTestApp = Installed.f_FindEqual("TestApp");
			DMibAssertTrue(pTestApp != nullptr);
			DMibExpect(pTestApp->m_Status, ==, "Launched");
			DMibExpect(pTestApp->m_LaunchEnvironment, ==, "TestEnv");

			auto Environments = co_await fGetEnvironments();
			auto pEnvironment = Environments.f_FindEqual("TestEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			DMibExpect(pEnvironment->m_Status, ==, "Running");
			DMibExpectTrue(pEnvironment->m_Applications.f_FindEqual("TestApp") != nullptr);
		}

		{
			DMibTestPath("Agent Files");

			CStr StorageDirectory = AppManagerInfo.m_RootDirectory / ".Environment/TestEnv";

			TCSet<CStr> AgentFileNames;
			for (auto &File : CFile::fs_FindFiles(StorageDirectory / "Agent/*", EFileAttrib_File | EFileAttrib_Directory, true, false))
				AgentFileNames[CFile::fs_GetFile(File)];

			DMibExpectTrue(AgentFileNames.f_FindEqual("AppManagerSettings.json") != nullptr);
			DMibExpectTrue(AgentFileNames.f_FindEqual("NotAgentFile.txt") == nullptr);
			DMibExpectTrue(AgentFileNames.f_FindEqual("TrustDatabase.AppManager") == nullptr);
			DMibExpectTrue(CFile::fs_FileExists(StorageDirectory / "State/TrustDatabase.AppManager", EFileAttrib_Directory | EFileAttrib_File));
		}

		{
			DMibTestPath("Agent Remove Known Host");

			CStr AgentExecutable;
			for (auto &File : CFile::fs_FindFiles(AppManagerInfo.m_RootDirectory / ".Environment/TestEnv/Agent/*", EFileAttrib_File, true, false))
			{
				if (CFile::fs_GetFileNoExt(File) == "AppManager")
					AgentExecutable = File;
			}
			DMibAssert(AgentExecutable, !=, "");

			auto Result = co_await AppManagerTestHelper.f_LaunchSimple(AgentExecutable, {"--remove-known-host", AppManagerInfo.f_GetHostID()}, CFile::fs_GetPath(AgentExecutable))
				.f_Timeout(g_Timeout, "Timed out removing known host in agent")
			;
			DMibExpect(Result.m_ExitCode, !=, 0u);
			DMibExpect(Result.f_GetCombinedOut().f_Find("Known hosts are only kept by a running host AppManager"), >=, 0);

			auto Environments = co_await fGetEnvironments();
			auto pEnvironment = Environments.f_FindEqual("TestEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			DMibExpect(pEnvironment->m_Status, ==, "Running");
		}

		{
			DMibTestPath("Stop And Start");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_Stop)("TestApp").f_Timeout(g_Timeout, "Timed out stopping application");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_Start)("TestApp").f_Timeout(g_Timeout, "Timed out starting application");

			auto Installed = co_await fGetInstalled();
			auto pTestApp = Installed.f_FindEqual("TestApp");
			DMibAssertTrue(pTestApp != nullptr);
			DMibExpect(pTestApp->m_Status, ==, "Launched");

			auto StartAgainResult = co_await Interface.f_CallActor(&CAppManagerInterface::f_Start)("TestApp").f_Timeout(g_Timeout, "Timed out starting application").f_Wrap();
			DMibExpectFalse(StartAgainResult);
			if (!StartAgainResult)
				DMibExpect(StartAgainResult.f_GetExceptionStr().f_Find("Application already started"), >=, 0);
		}

		{
			DMibTestPath("Stop Environment");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStop)("TestEnv").f_Timeout(g_Timeout, "Timed out stopping environment");

			auto Environments = co_await fGetEnvironments();
			auto pEnvironment = Environments.f_FindEqual("TestEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			DMibExpect(pEnvironment->m_Status, ==, "Stopped");
		}

		{
			DMibTestPath("Application Start Keeps Environment Stopped");

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_Start)("TestApp").f_Timeout(g_Timeout, "Timed out starting application").f_Wrap();
			DMibExpectFalse(Result);

			auto Environments = co_await fGetEnvironments();
			auto pEnvironment = Environments.f_FindEqual("TestEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			DMibExpect(pEnvironment->m_Status, ==, "Stopped");
		}

		{
			DMibTestPath("Environment Start Relaunches Applications");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStart)("TestEnv").f_Timeout(g_Timeout, "Timed out starting environment");

			auto Environments = co_await fGetEnvironments();
			auto pEnvironment = Environments.f_FindEqual("TestEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			DMibExpect(pEnvironment->m_Status, ==, "Running");

			CStr Status = co_await fWaitForStatus(fIsLaunched);
			DMibExpect(Status, ==, "Launched");
		}

		{
			DMibTestPath("Manual Stop During Restart Wins");

			// Collect status notifications so a fast relaunch cannot hide the preceding stop from the test.
			struct CReportedStatuses
			{
				CStr m_InitialStatus;
				bool m_bInitial = false;
				bool m_bLeftLaunched = false;
				bool m_bStopping = false;
			};

			// Subscribe separately for each restart so queued events from a previous launch cannot satisfy the wait.
			auto fSubscribeStatuses = [&](TCSharedPointer<CReportedStatuses> const &_pReported) -> TCFuture<TCActorSubscriptionWithID<>>
				{
					return Interface.f_CallActor(&CAppManagerInterface::f_SubscribeChangeNotifications)
						(
							CAppManagerInterface::CSubscribeChangeNotifications
							{
								.m_fOnNotification = g_ActorFunctor / [_pReported, pChanges](CAppManagerInterface::COnChangeNotificationParams _Params) -> TCFuture<void>
								{
									for (auto &Change : _Params.m_Changes)
									{
										if (Change.m_Application != "TestApp")
											continue;

										CStr Status;
										if (Change.m_Change.f_IsOfType<CAppManagerInterface::CApplicationChange_Status>())
											Status = Change.m_Change.f_GetAsType<CAppManagerInterface::CApplicationChange_Status>().m_Status;
										else if (Change.m_Change.f_IsOfType<CAppManagerInterface::CApplicationChange_AddOrChangeInfo>())
											Status = Change.m_Change.f_GetAsType<CAppManagerInterface::CApplicationChange_AddOrChangeInfo>().m_Info.m_Status;
										else
											continue;

										if (!_pReported->m_bInitial)
										{
											_pReported->m_InitialStatus = Status;
											continue;
										}

										if (Status != "Launched")
											_pReported->m_bLeftLaunched = true;

										if (Status == "Stopping")
											_pReported->m_bStopping = true;
									}

									if (_Params.m_bInitial)
										_pReported->m_bInitial = true;

									pChanges->f_Changed();
									co_return {};
								}
								, .m_bWaitForNotification = false
							}
						)
						.f_Timeout(g_Timeout, "Timed out subscribing to application changes")
					;
				}
			;

			TCSharedPointer<CReportedStatuses> pReported = fg_Construct();
			auto StatusSubscription = co_await fSubscribeStatuses(pReported);
			auto DestroyStatusSubscription = co_await fg_AsyncDestroy
				(
					[&]() -> TCFuture<void>
					{
						auto ToDestroy = fg_Move(StatusSubscription);
						co_await ToDestroy->f_Destroy();
						co_return {};
					}
				)
			;

			co_await pChanges->f_WaitFor
				(
					"the initial change notification"
					, g_Timeout
					, [&]
					{
						return pReported->m_bInitial;
					}
				)
			;

			TCFuture<void> RestartFuture = Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRestart)("TestEnv");

			co_await pChanges->f_WaitFor
				(
					"the restart to stop the application"
					, g_Timeout
					, [&]
					{
						return pReported->m_bLeftLaunched;
					}
				)
			;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStop)("TestEnv").f_Timeout(g_Timeout, "Timed out stopping environment");

			auto fIsStopError = [](CStr const &_Error)
				{
					return _Error.f_Find("Environment 'TestEnv' was stopped") >= 0
						|| _Error.f_Find("Environment 'TestEnv' is stopping") >= 0
						|| _Error.f_Find("The start of environment 'TestEnv' was aborted") >= 0
					;
				}
			;

			auto RestartResult = co_await fg_Move(RestartFuture).f_Timeout(g_Timeout, "Timed out restarting environment").f_Wrap();
			if (!RestartResult && !fIsStopError(RestartResult.f_GetExceptionStr()))
				DMibExpect(RestartResult.f_GetExceptionStr(), ==, "an error of the stop");

			auto Environments = co_await fGetEnvironments();
			auto pEnvironment = Environments.f_FindEqual("TestEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			if (pEnvironment->m_Status != "Stopped" && !fIsStopError(pEnvironment->m_Status))
				DMibExpect(pEnvironment->m_Status, ==, "Stopped");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStart)("TestEnv").f_Timeout(g_Timeout, "Timed out starting environment");

			CStr Status = co_await fWaitForStatus(fIsLaunched);
			DMibExpect(Status, ==, "Launched");

			{
				DMibTestPath("Application Stop");

				TCSharedPointer<CReportedStatuses> pAppStopReported = fg_Construct();
				auto AppStopStatusSubscription = co_await fSubscribeStatuses(pAppStopReported);
				auto DestroyAppStopStatusSubscription = co_await fg_AsyncDestroy
					(
						[&]() -> TCFuture<void>
						{
							auto ToDestroy = fg_Move(AppStopStatusSubscription);
							co_await ToDestroy->f_Destroy();
							co_return {};
						}
					)
				;

				co_await pChanges->f_WaitFor
					(
						"the initial change notification"
						, g_Timeout
						, [&]
						{
							return pAppStopReported->m_bInitial;
						}
					)
				;
				DMibAssert(pAppStopReported->m_InitialStatus, ==, "Launched");

				TCFuture<void> AppStopRestartFuture = Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRestart)("TestEnv");

				co_await pChanges->f_WaitFor
					(
						"the restart to stop the application"
						, g_Timeout
						, [&]
						{
							return pAppStopReported->m_bStopping;
						}
					)
				;

				co_await Interface.f_CallActor(&CAppManagerInterface::f_Stop)("TestApp").f_Timeout(g_Timeout, "Timed out stopping application");
				co_await fg_Move(AppStopRestartFuture).f_Timeout(g_Timeout, "Timed out restarting environment");

				auto Installed = co_await fGetInstalled();
				auto pTestApp = Installed.f_FindEqual("TestApp");
				DMibAssertTrue(pTestApp != nullptr);
				DMibExpect(pTestApp->m_Status, !=, "Launched");

				co_await Interface.f_CallActor(&CAppManagerInterface::f_Start)("TestApp").f_Timeout(g_Timeout, "Timed out starting application");

				CStr StartedStatus = co_await fWaitForStatus(fIsLaunched);
				DMibExpect(StartedStatus, ==, "Launched");
			}
		}

		{
			DMibTestPath("Back To Host Launch");

			CAppManagerInterface::CApplicationChangeSettings ChangeSettings;
			CAppManagerInterface::CApplicationSettings Settings;
			Settings.m_LaunchEnvironment = CStr("");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_ChangeSettings)("TestApp", ChangeSettings, Settings).f_Timeout(g_Timeout, "Timed out changing application settings");

			auto Installed = co_await fGetInstalled();
			auto pTestApp = Installed.f_FindEqual("TestApp");
			DMibAssertTrue(pTestApp != nullptr);
			DMibExpect(pTestApp->m_Status, ==, "Launched");
			DMibExpect(pTestApp->m_LaunchEnvironment, ==, "");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRemove)("TestEnv").f_Timeout(g_Timeout, "Timed out removing environment");
		}

		{
			DMibTestPath("Confined To Parent Application");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Local;
			Settings.m_AutoStart = false;
			Settings.m_AgentApplication = CStr("Agent");
			Settings.m_ParentApplication = CStr("Agent");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("ConfinedEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			auto Environments = co_await fGetEnvironments();
			auto pEnvironment = Environments.f_FindEqual("ConfinedEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			DMibExpect(pEnvironment->m_ParentApplication, ==, "Agent");
		}

		{
			DMibTestPath("Launch Creates Agent Root Under Parent");

			CAppManagerInterface::CApplicationChangeSettings ChangeSettings;
			CAppManagerInterface::CApplicationSettings Settings;
			Settings.m_LaunchEnvironment = CStr("ConfinedEnv");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_ChangeSettings)("TestApp", ChangeSettings, Settings).f_Timeout(g_Timeout, "Timed out changing application settings");

			auto Installed = co_await fGetInstalled();
			auto pTestApp = Installed.f_FindEqual("TestApp");
			DMibAssertTrue(pTestApp != nullptr);
			DMibExpect(pTestApp->m_Status, ==, "Launched");

			CStr ConfinedRoot = AppManagerInfo.m_RootDirectory / "App/Agent/.Environment/ConfinedEnv";
			CStr UnconfinedRoot = AppManagerInfo.m_RootDirectory / ".Environment/ConfinedEnv";
			DMibExpectTrue(CFile::fs_FileExists(ConfinedRoot, EFileAttrib_Directory));
			DMibExpectFalse(CFile::fs_FileExists(UnconfinedRoot, EFileAttrib_Directory));
		}

		{
			DMibTestPath("Parent Application Remove Protected");

			auto Result = co_await Interface.f_CallActor(&CAppManagerInterface::f_Remove)
				("Agent", CAppManagerInterface::CApplicationRemove())
				.f_Timeout(g_Timeout, "Timed out removing application")
				.f_Wrap()
			;
			DMibExpectFalse(Result);
		}

		{
			DMibTestPath("Confined Cleanup");

			CAppManagerInterface::CApplicationChangeSettings ChangeSettings;
			CAppManagerInterface::CApplicationSettings Settings;
			Settings.m_LaunchEnvironment = CStr("");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_ChangeSettings)("TestApp", ChangeSettings, Settings).f_Timeout(g_Timeout, "Timed out changing application settings");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRemove)("ConfinedEnv").f_Timeout(g_Timeout, "Timed out removing environment");
		}

		{
			DMibTestPath("Automatic Start Retries A Failed Preparation");

			// A file in place of the agent directory makes the preparation fail
			CStr AgentDirectory = AppManagerInfo.m_RootDirectory / ".Environment/RetriedEnv/Agent";
			CFile::fs_CreateDirectory(CFile::fs_GetPath(AgentDirectory));
			CFile::fs_WriteStringToFile(AgentDirectory, "Blocked");

			auto fWaitForEnvironment = [&](CStr const &_Status) -> TCUnsafeFuture<CStr>
				{
					NTime::CStopwatch Stopwatch{true};
					CStr Status;
					while (Stopwatch.f_GetTime() < g_Timeout)
					{
						auto Environments = co_await fGetEnvironments();
						auto pEnvironment = Environments.f_FindEqual("RetriedEnv");
						if (pEnvironment)
							Status = pEnvironment->m_Status;

						if (Status.f_Find(_Status) >= 0)
							break;

						co_await fg_Timeout(0.05);
					}

					co_return Status;
				}
			;

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Local;
			Settings.m_AutoStart = true;
			Settings.m_AgentApplication = CStr("Agent");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("RetriedEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			CStr FailedStatus = co_await fWaitForEnvironment("Failed to install the agent files");
			DMibExpect(FailedStatus.f_Find("Failed to install the agent files"), >=, 0);

			CFile::fs_DeleteFile(AgentDirectory);

			CStr RetriedStatus = co_await fWaitForEnvironment("Running");
			DMibExpect(RetriedStatus, ==, "Running");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStop)("RetriedEnv").f_Timeout(g_Timeout, "Timed out stopping environment");
			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRemove)("RetriedEnv").f_Timeout(g_Timeout, "Timed out removing environment");
		}

#ifndef DPlatformFamily_Windows
		{
			DMibTestPath("Exit Before Registration Fails The Launch");

			CStr PackageDirectory = AppManagerTestHelper.f_RootDirectory() / "ExitingApplication";

			co_await
				(
					g_Dispatch / [PackageDirectory, HostPlatform = AppManagerTestHelper.m_pState->m_PackageInfo.m_VersionID.m_Platform]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "ExitingApplication";
						VersionInfo["Version"] = "master/1.0.0";
						VersionInfo["Platform"] = HostPlatform;

						CFile::fs_CreateDirectory(PackageDirectory);
						CFile::fs_WriteStringToFile(PackageDirectory / "ExitingApplicationVersionInfo.json", VersionInfo.f_ToString());
						CFile::fs_WriteStringToFile(PackageDirectory / "Exit.sh", "#!/bin/bash\nexit 1\n", false);
						CFile::fs_SetAttributes
							(
								PackageDirectory / "Exit.sh"
								, CFile::fs_GetAttributes(PackageDirectory / "Exit.sh") | EFileAttrib_UserExecute | EFileAttrib_UnixAttributesValid
							)
						;
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating package")
			;

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Local;
			Settings.m_AutoStart = false;
			Settings.m_AgentApplication = CStr("Agent");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("ExitingEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			auto Result = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					,
					{
						"--application-add"
						, "--from-file"
						, PackageDirectory
						, "--name"
						, "ExitingApplication"
						, "--executable"
						, "Exit.sh"
						, "--distributed-app"
						, "--launch-environment"
						, "ExitingEnv"
					}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding application")
			;

			DMibExpect(Result.m_ExitCode, !=, 0u);
			DMibExpect(Result.f_GetCombinedOut().f_Find("Failed to launch app"), >=, 0);
			DMibExpect(Result.f_GetCombinedOut().f_Find("Exited with 1"), >=, 0);

			co_await Interface.f_CallActor(&CAppManagerInterface::f_Remove)
				("ExitingApplication", CAppManagerInterface::CApplicationRemove())
				.f_Timeout(g_Timeout, "Timed out removing application")
			;
			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStop)("ExitingEnv").f_Timeout(g_Timeout, "Timed out stopping environment");
			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentRemove)("ExitingEnv").f_Timeout(g_Timeout, "Timed out removing environment");
		}

		{
			DMibTestPath("Shutdown Doesn't Wait For Work In An Environment");

			CStr TestDirectory = AppManagerTestHelper.f_RootDirectory() / "HeldUpdate";
			CStr ScriptPath = TestDirectory / "PreUpdate.sh";
			CStr ScriptStartedPath = TestDirectory / "PreUpdate.Started";
			CStr ScriptCommandIDPath = TestDirectory / "PreUpdate.CommandID";
			CStr StubbornDirectory = TestDirectory / "Stubborn";
			CStr StubbornStartedPath = TestDirectory / "Stubborn.Started";
			CStr StubbornCommandIDPath = TestDirectory / "Stubborn.CommandID";

			TCSharedPointer<CTestStateChanges> pScriptChanges = fg_Construct();
			co_await AppManagerTestHelper.f_SignalFileChanges(pScriptChanges, "PreUpdate.Started");

			TCSharedPointer<CTestStateChanges> pStubbornChanges = fg_Construct();
			co_await AppManagerTestHelper.f_SignalFileChanges(pStubbornChanges, "Stubborn.Started");

			co_await
				(
					g_Dispatch / [=, HostPlatform = AppManagerTestHelper.m_pState->m_PackageInfo.m_VersionID.m_Platform]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						for (auto &Version : {CStr("1.0.0"), CStr("1.0.1")})
						{
							CStr PackageDirectory = TestDirectory / Version;

							CEJsonSorted VersionInfo;
							VersionInfo["Application"] = "HeldUpdate";
							VersionInfo["Version"] = "master/{}"_f << Version;
							VersionInfo["Platform"] = HostPlatform;

							CFile::fs_CreateDirectory(PackageDirectory);
							CFile::fs_WriteStringToFile(PackageDirectory / "HeldUpdateVersionInfo.json", VersionInfo.f_ToString());
						}

						// A child keeps script output open until it exits. Hold that child to verify shutdown ends it with the script.
						CFile::fs_WriteStringToFile
							(
								ScriptPath
								, "#!/bin/bash\n"
								"sleep 600 &\n"
								"echo $! > '{}'\n"
								"touch '{}'\n"
								"wait\n"_f
								<< ScriptCommandIDPath
								<< ScriptStartedPath
								, false
							)
						;

						{
							CEJsonSorted VersionInfo;
							VersionInfo["Application"] = "Stubborn";
							VersionInfo["Version"] = "master/1.0.0";
							VersionInfo["Platform"] = HostPlatform;

							CFile::fs_CreateDirectory(StubbornDirectory);
							CFile::fs_WriteStringToFile(StubbornDirectory / "StubbornVersionInfo.json", VersionInfo.f_ToString());

							CStr ExecutablePath = StubbornDirectory / "Stubborn.sh";
							CFile::fs_WriteStringToFile
								(
									ExecutablePath
									, "#!/bin/bash\n"
									"trap '' TERM\n"
									"sleep 600 &\n"
									"echo $! > '{}'\n"
									"touch '{}'\n"
									"wait\n"_f
									<< StubbornCommandIDPath
									<< StubbornStartedPath
									, false
								)
							;
							CFile::fs_SetAttributes(ExecutablePath, EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute);
						}

						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating packages")
			;

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Local;
			Settings.m_AutoStart = false;
			Settings.m_AgentApplication = CStr("Agent");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("ShutdownEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			// Clean up any surviving commands on test failure because their open output can keep the test running.
			auto KillCommands = co_await fg_AsyncDestroy
				(
					[&]() -> TCFuture<void>
					{
						TCVector<CStr> CommandIDPaths{ScriptCommandIDPath, StubbornCommandIDPath};
						for (auto &CommandIDPath : CommandIDPaths)
							co_await CAppManagerTestHelper::fs_KillCommandIfRunning(CommandIDPath).f_Timeout(g_Timeout, "Timed out killing the command");
						co_return {};
					}
				)
			;

			auto AddResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					,
					{
						"--application-add"
						, "--from-file"
						, TestDirectory / "1.0.0"
						, "--name"
						, "HeldUpdate"
						, "--launch-environment"
						, "ShutdownEnv"
						, "--update-script-pre-update"
						, ScriptPath
					}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding application")
			;
			DMibAssert(AddResult.m_ExitCode, ==, 0u);

			auto AddStubbornResult = co_await AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					,
					{
						"--application-add"
						, "--from-file"
						, StubbornDirectory
						, "--name"
						, "Stubborn"
						, "--executable"
						, "Stubborn.sh"
						, "--launch-environment"
						, "ShutdownEnv"
					}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding application")
			;
			DMibAssert(AddStubbornResult.m_ExitCode, ==, 0u);

			auto fWaitForFile = [&](CStr const &_Path, TCSharedPointer<CTestStateChanges> const &_pChanges) -> TCUnsafeFuture<bool>
				{
					// Watch marker files because the scripts create them without sending AppManager notifications.
					NTime::CStopwatch Stopwatch{true};
					while (true)
					{
						umint Generation = _pChanges->m_Generation;
						bool bExists = co_await
							(
								g_Dispatch / [_Path]()
								{
									return CFile::fs_FileExists(_Path);
								}
							)
						;
						if (bExists || !co_await _pChanges->f_WaitForChange(Generation, g_Timeout - Stopwatch.f_GetTime()))
							co_return bExists;
					}
				}
			;

			DMibAssertTrue(co_await fWaitForFile(StubbornStartedPath, pStubbornChanges));

			auto HeldUpdate = AppManagerTestHelper.f_LaunchSimple
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-update-from-file", "--name", "HeldUpdate", TestDirectory / "1.0.1"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out updating application")
			;

			DMibAssertTrue(co_await fWaitForFile(ScriptStartedPath, pScriptChanges));

			NTime::CStopwatch Stopwatch{true};
			co_await AppManagerInfo.m_Launch->f_Destroy().f_Timeout(g_Timeout, "Timed out stopping the AppManager");
			AppManagerInfo.m_Launch.f_Clear();
			DMibExpect(Stopwatch.f_GetTime(), <, c_ShutdownTimeout + 13.0);

			auto UpdateResult = co_await fg_Move(HeldUpdate);
			DMibExpect(UpdateResult.m_ExitCode, !=, 0u);

			for (auto &CommandIDPath : {ScriptCommandIDPath, StubbornCommandIDPath})
			{
				DMibTestPath(CFile::fs_GetFile(CommandIDPath));

				bool bCommandRunning = co_await CAppManagerTestHelper::fs_KillCommandIfRunning(CommandIDPath).f_Timeout(g_Timeout, "Timed out checking the command");
				DMibExpectFalse(bCommandRunning);
			}
		}
#endif

		co_return {};
	};

#ifndef DPlatformFamily_Windows
	DMibTestSuite("Application Files Below Links")
	{
		CStr RootDirectory = CFile::fs_GetProgramDirectory() / "AppManagerEnvironmentFiles";
		CStr ApplicationDirectory = RootDirectory / "App";
		CStr OutsideDirectory = RootDirectory / "Outside";

		fg_TestAddCleanupPath(RootDirectory);

		if (CFile::fs_FileExists(RootDirectory))
			CFile::fs_DeleteDirectoryRecursive(RootDirectory);

		CFile::fs_CreateDirectory(ApplicationDirectory);
		CFile::fs_CreateDirectory(OutsideDirectory);
		CFile::fs_WriteStringToFile(OutsideDirectory / "Data.txt", "Outside", false);
		CFile::fs_CreateSymbolicLink(OutsideDirectory, ApplicationDirectory / "Linked", EFileAttrib_Directory, ESymbolicLinkFlag_None);

		{
			DMibTestPath("Delete Below Link");

			fg_AppManager_DeleteApplicationFile(ApplicationDirectory, "Linked/Data.txt");
			DMibExpectTrue(CFile::fs_FileExists(OutsideDirectory / "Data.txt", EFileAttrib_File));
		}

		{
			DMibTestPath("Delete Directory Link");

			fg_AppManager_DeleteApplicationFile(ApplicationDirectory, "Linked");
			DMibExpectFalse(CFile::fs_FileExists(ApplicationDirectory / "Linked", EFileAttrib_Link));
			DMibExpectTrue(CFile::fs_FileExists(OutsideDirectory / "Data.txt", EFileAttrib_File));
		}

		{
			DMibTestPath("Create Replaces Link");

			CFile::fs_CreateSymbolicLink(OutsideDirectory, ApplicationDirectory / "Linked", EFileAttrib_Directory, ESymbolicLinkFlag_None);

			fg_AppManager_CreateApplicationDirectory(ApplicationDirectory, "Linked/Sub");
			DMibExpectFalse(CFile::fs_FileExists(ApplicationDirectory / "Linked", EFileAttrib_Link));
			DMibExpectTrue(CFile::fs_FileExists(ApplicationDirectory / "Linked/Sub", EFileAttrib_Directory));
			DMibExpectFalse(CFile::fs_FileExists(OutsideDirectory / "Sub"));
			DMibExpectTrue(CFile::fs_FileExists(OutsideDirectory / "Data.txt", EFileAttrib_File));
		}
	};

#endif

	DMibTestSuite("Directory Owners")
	{
		CStr RootDirectory = CFile::fs_GetProgramDirectory() / "AppManagerDirectoryOwners";
		fg_TestAddCleanupPath(RootDirectory);
		CFile::fs_CreateDirectory(RootDirectory);

		DMibExpect(fg_AppManager_UntrustedDirectoryOwner(RootDirectory), ==, "");

#ifdef DPlatformFamily_Windows
		if (!(CFile::fs_GetValidAttributes() & EFileAttrib_UnixAttributesValid))
			return;

		CStr Owner = CFile::fs_GetOwner(RootDirectory);
		try
		{
			CFile::fs_SetOwner(RootDirectory, "S-1-5-32-545"); // Users
		}
		catch (NException::CException const &)
		{
			DMibConOut("Skipped: the user cannot give a directory to another account\n");
			return;
		}

		CStr Untrusted = fg_AppManager_UntrustedDirectoryOwner(RootDirectory);
		DMibExpect(Untrusted, !=, "");
		DMibExpect(Untrusted, ==, CFile::fs_GetOwner(RootDirectory));

		for (auto pTrusted : {"S-1-5-18", "S-1-5-32-544"}) // SYSTEM and Administrators
		{
			DMibTestPath(pTrusted);
			CFile::fs_SetOwner(RootDirectory, pTrusted);
			DMibExpect(fg_AppManager_UntrustedDirectoryOwner(RootDirectory), ==, "");
		}

		CFile::fs_SetOwner(RootDirectory, Owner);
#else
		DMibExpect(fg_AppManager_UntrustedDirectoryOwner("/usr"), ==, "");
#endif
	};

	DMibTestSuite("Application Owners Below Links")
	{
		if (!CFile::fs_CanCreateSymbolicLink(EFileAttrib_File, ESymbolicLinkFlag_None))
		{
			DMibConOut("Skipped: the user cannot create symbolic links\n");
			return;
		}

		CStr RootDirectory = CFile::fs_GetProgramDirectory() / "AppManagerApplicationOwners";
		CStr ApplicationDirectory = RootDirectory / "App";
		CStr OutsideDirectory = RootDirectory / "Outside";

		fg_TestAddCleanupPath(RootDirectory);

		if (CFile::fs_FileExists(RootDirectory))
			CFile::fs_DeleteDirectoryRecursive(RootDirectory);

		CFile::fs_CreateDirectory(ApplicationDirectory / "A/B");
		CFile::fs_CreateDirectory(OutsideDirectory / "Sub");
		CFile::fs_WriteStringToFile(ApplicationDirectory / "A/B/Executable", "", false);
		CFile::fs_WriteStringToFile(OutsideDirectory / "Executable", "", false);
		CFile::fs_CreateSymbolicLink(OutsideDirectory, ApplicationDirectory / "Linked", EFileAttrib_Directory, ESymbolicLinkFlag_None);
		CFile::fs_CreateSymbolicLink(OutsideDirectory / "Executable", ApplicationDirectory / "LinkedExecutable", EFileAttrib_File, ESymbolicLinkFlag_None);
		CFile::fs_CreateDirectory(ApplicationDirectory / "Real");
		CFile::fs_CreateSymbolicLink(OutsideDirectory, ApplicationDirectory / "Real/Linked", EFileAttrib_Directory, ESymbolicLinkFlag_None);

		{
			DMibTestPath("Low Port Executables");

			DMibExpect(fg_AppManager_LowPortExecutablePath(ApplicationDirectory, "A/B/Executable"), ==, ApplicationDirectory / "A/B/Executable");
			DMibExpect(fg_AppManager_LowPortExecutablePath(ApplicationDirectory, "Linked/Executable"), ==, "");
			DMibExpect(fg_AppManager_LowPortExecutablePath(ApplicationDirectory, "LinkedExecutable"), ==, "");
			DMibExpect(fg_AppManager_LowPortExecutablePath(ApplicationDirectory, "Missing"), ==, "");
		}

		// Choose another group the current user belongs to so the assertions can detect which directories changed group.
		CStr CurrentGroup = CFile::fs_GetGroup(OutsideDirectory / "Sub");
		CStr OtherGroup;
#ifdef DPlatformFamily_Windows
		CFile::fs_SetGroup(OutsideDirectory / "Executable", "S-1-5-32-545"); // Users
		OtherGroup = CFile::fs_GetGroup(OutsideDirectory / "Executable");
		if (OtherGroup == CurrentGroup)
			OtherGroup.f_Clear();
#else
		{
			gid_t Groups[256];
			int nGroups = ::getgroups(256, Groups);
			for (int iGroup = 0; iGroup < nGroups && OtherGroup.f_IsEmpty(); ++iGroup)
			{
				NMib::NPlatform::CGetGrGidState State;
				if (group *pGroup = NMib::NPlatform::fg_Helper_GetGrGid(Groups[iGroup], State); pGroup && CurrentGroup != pGroup->gr_name)
					OtherGroup = pGroup->gr_name;
			}
		}
#endif

		if (!OtherGroup.f_IsEmpty())
		{
			DMibTestPath("Files That Need Owners");

			CStr File = ApplicationDirectory / "A/B/Executable";
			CStr FileGroup = CFile::fs_GetGroup(File);
			DMibExpectFalse(fg_AppManager_ApplicationFileNeedsOwners(File, "", ""));
			DMibExpectFalse(fg_AppManager_ApplicationFileNeedsOwners(File, "", FileGroup));
			DMibExpectTrue(fg_AppManager_ApplicationFileNeedsOwners(File, "", OtherGroup));
			DMibExpectFalse(fg_AppManager_ApplicationFileNeedsOwners(ApplicationDirectory / "A/B", "", OtherGroup));
			DMibExpectFalse(fg_AppManager_ApplicationFileNeedsOwners(ApplicationDirectory / "LinkedExecutable", "", OtherGroup));

			CFile::fs_CreateHardLink(File, OutsideDirectory / "HardLink");
			DMibTest(!DMibExpr(fg_AppManager_ApplicationFileNeedsOwners(File, "", OtherGroup)))(ETestFlag_NoValues);
		}

		{
			DMibTestPath("Owners");

			if (OtherGroup.f_IsEmpty())
				DMibConOut("Owners skipped: the user is in no other group\n");
			else
			{
				fg_AppManager_SetApplicationDirectoryOwners(ApplicationDirectory, ApplicationDirectory, {"A/B", "Linked/Sub", "Linked", "Real/Linked/Sub"}, "", OtherGroup);

				DMibExpect(CFile::fs_GetGroup(ApplicationDirectory / "Real"), ==, OtherGroup);
				DMibExpect(CFile::fs_GetGroup(ApplicationDirectory / "A/B"), ==, OtherGroup);
				DMibExpect(CFile::fs_GetGroup(ApplicationDirectory / "A"), ==, OtherGroup);
				DMibExpect(CFile::fs_GetGroup(ApplicationDirectory), ==, OtherGroup);
				DMibExpect(CFile::fs_GetGroup(OutsideDirectory / "Sub"), ==, CurrentGroup);
				DMibExpect(CFile::fs_GetGroup(OutsideDirectory), ==, CurrentGroup);
			}
		}

		{
			DMibTestPath("Linked Application Directory");

			CStr MovedDirectory = RootDirectory / "Moved";
			CStr LinkedApplicationDirectory = RootDirectory / "LinkedApp";
			CFile::fs_CreateDirectory(MovedDirectory / "A");
			CFile::fs_CreateSymbolicLink(OutsideDirectory, MovedDirectory / "Linked", EFileAttrib_Directory, ESymbolicLinkFlag_None);
			CFile::fs_CreateSymbolicLink("Moved", LinkedApplicationDirectory, EFileAttrib_Directory, ESymbolicLinkFlag_Relative);

			CStr Group = CFile::fs_GetGroup(MovedDirectory);
			fg_AppManager_SetApplicationDirectoryOwners(LinkedApplicationDirectory, LinkedApplicationDirectory, {"A", "Linked/Sub"}, "", Group);

			DMibExpect(CFile::fs_GetGroup(MovedDirectory / "A"), ==, Group);
			DMibExpect(CFile::fs_GetGroup(MovedDirectory), ==, Group);
		}

#ifndef DPlatformFamily_Windows
		// The filesystem resolves .. after following earlier links in the target.
		{
			DMibTestPath("Linked Application Directory Through Link And Parent");

			CFile::fs_CreateDirectory(RootDirectory / "Real/Sub");
			CFile::fs_CreateDirectory(RootDirectory / "Real/Apps/App/A");
			CFile::fs_CreateSymbolicLink("Real/Sub", RootDirectory / "Via", EFileAttrib_Directory, ESymbolicLinkFlag_None);
			CFile::fs_CreateSymbolicLink("Via/../Apps/App", RootDirectory / "ViaApp", EFileAttrib_Directory, ESymbolicLinkFlag_None);

			// Textually normalizing Via/.. in this fixture reaches a different directory.
			CFile::fs_CreateDirectory(RootDirectory / "Decoy/A");
			CFile::fs_CreateDirectory(RootDirectory / "Apps");
			CFile::fs_CreateSymbolicLink("../Decoy", RootDirectory / "Apps/App", EFileAttrib_Directory, ESymbolicLinkFlag_None);
			CStr DecoyGroup = CFile::fs_GetGroup(RootDirectory / "Decoy/A");

			if (OtherGroup.f_IsEmpty())
				DMibConOut("Owners through link and parent skipped: the user is in no other group\n");
			else
			{
				fg_AppManager_SetApplicationDirectoryOwners(RootDirectory / "ViaApp", RootDirectory / "ViaApp", {"A"}, "", OtherGroup);

				DMibExpect(CFile::fs_GetGroup(RootDirectory / "Real/Apps/App/A"), ==, OtherGroup);
				DMibExpect(CFile::fs_GetGroup(RootDirectory / "Real/Apps/App"), ==, OtherGroup);
				DMibExpect(CFile::fs_GetGroup(RootDirectory / "Decoy/A"), ==, DecoyGroup);
			}
		}
#endif

		// Only the parent account controls the linked child path, so the child ownership change cannot follow it.
		{
			DMibTestPath("Linked Child Application Directory");

			CStr ParentDirectory = RootDirectory / "Parent";
			CStr ChildTarget = RootDirectory / "ChildTarget";
			CFile::fs_CreateDirectory(ParentDirectory);
			CFile::fs_CreateDirectory(ChildTarget / "A");
			CFile::fs_CreateSymbolicLink(ChildTarget, ParentDirectory / "Child", EFileAttrib_Directory, ESymbolicLinkFlag_None);

			if (OtherGroup.f_IsEmpty())
				DMibConOut("Linked Child Application Directory skipped: the user is in no other group\n");
			else
			{
				CStr TargetGroup = CFile::fs_GetGroup(ChildTarget);
				CStr ParentGroup = CFile::fs_GetGroup(ParentDirectory);
				fg_AppManager_SetApplicationDirectoryOwners(ParentDirectory, ParentDirectory / "Child", {"A", ".home"}, "", OtherGroup);

				DMibExpect(CFile::fs_GetGroup(ChildTarget), ==, TargetGroup);
				DMibExpect(CFile::fs_GetGroup(ChildTarget / "A"), ==, TargetGroup);
				DMibExpect(CFile::fs_GetGroup(ParentDirectory), ==, ParentGroup);
			}
		}

		{
			DMibTestPath("Child Application Directory");

			CStr ParentDirectory = RootDirectory / "Parent";
			CFile::fs_DeleteFile(ParentDirectory / "Child");
			CFile::fs_CreateDirectory(ParentDirectory / "Child/A");

			if (!OtherGroup.f_IsEmpty())
			{
				CStr ParentGroup = CFile::fs_GetGroup(ParentDirectory);
				fg_AppManager_SetApplicationDirectoryOwners(ParentDirectory, ParentDirectory / "Child", {"A"}, "", OtherGroup);

				DMibExpect(CFile::fs_GetGroup(ParentDirectory / "Child/A"), ==, OtherGroup);
				DMibExpect(CFile::fs_GetGroup(ParentDirectory / "Child"), ==, OtherGroup);
				DMibExpect(CFile::fs_GetGroup(ParentDirectory), ==, ParentGroup);
			}
		}
	};

#ifndef DPlatformFamily_Windows
	DMibTestSuite("Delete Environment Files")
	{
		CStr RootDirectory = CFile::fs_GetProgramDirectory() / "AppManagerDeleteEnvironmentFiles";
		CStr StorageDirectory = RootDirectory / "Storage";
		fg_TestAddCleanupPath(RootDirectory);

		if (CFile::fs_FileExists(RootDirectory))
			CFile::fs_DeleteDirectoryRecursive(RootDirectory);

		CFile::fs_CreateDirectory(StorageDirectory / "Agent");
		CFile::fs_CreateDirectory(StorageDirectory / "Data/Files");
		CFile::fs_WriteStringToFile(StorageDirectory / "Agent/AppManager", "Agent", false);
		CFile::fs_WriteStringToFile(StorageDirectory / "Data/DataDisk.img", "Kept", false);
		CFile::fs_WriteStringToFile(StorageDirectory / "DataDisk.img", "Deleted", false);
		CFile::fs_CreateDirectory(StorageDirectory / "Data/Root/App");
		CFile::fs_WriteStringToFile(StorageDirectory / "Data/Root/App/Data.txt", "Kept", false);

		DMibExpectTrue(fg_AppManager_DeleteEnvironmentFiles(StorageDirectory, {"Data/DataDisk.img", "Data/Root", "Missing.img"}, {}));
		DMibExpect(CFile::fs_ReadStringFromFile(StorageDirectory / "Data/Root/App/Data.txt"), ==, "Kept");
		DMibExpect(CFile::fs_ReadStringFromFile(StorageDirectory / "Data/DataDisk.img"), ==, "Kept");
		DMibExpectFalse(CFile::fs_FileExists(StorageDirectory / "Data/Files"));
		DMibExpectFalse(CFile::fs_FileExists(StorageDirectory / "Agent"));
		DMibExpectFalse(CFile::fs_FileExists(StorageDirectory / "DataDisk.img"));

		{
			DMibTestPath("Nothing Kept");

			DMibExpectFalse(fg_AppManager_DeleteEnvironmentFiles(StorageDirectory, {"DataDisk.img"}, {}));
			DMibExpectFalse(CFile::fs_FileExists(StorageDirectory / "Data"));
		}
	};

	DMibTestSuite("Replace Application Files Below Links")
	{
		CStr RootDirectory = CFile::fs_GetProgramDirectory() / "AppManagerReplaceApplicationFiles";
		CStr ApplicationDirectory = RootDirectory / "App";
		CStr SourceDirectory = RootDirectory / "Source";
		CStr OutsideDirectory = RootDirectory / "Outside";

		fg_TestAddCleanupPath(RootDirectory);

		if (CFile::fs_FileExists(RootDirectory))
			CFile::fs_DeleteDirectoryRecursive(RootDirectory);

		CFile::fs_CreateDirectory(ApplicationDirectory);
		CFile::fs_CreateDirectory(SourceDirectory / "Linked");
		CFile::fs_CreateDirectory(OutsideDirectory);
		CFile::fs_WriteStringToFile(OutsideDirectory / "Data.txt", "Outside", false);
		CFile::fs_WriteStringToFile(ApplicationDirectory / "Old.txt", "Old", false);
		CFile::fs_WriteStringToFile(SourceDirectory / "Linked/New.txt", "New", false);
		CFile::fs_WriteStringToFile(SourceDirectory / "Top.txt", "Top", false);
		CFile::fs_CreateSymbolicLink(OutsideDirectory, ApplicationDirectory / "Linked", EFileAttrib_Directory, ESymbolicLinkFlag_None);
		CFile::fs_CreateSymbolicLink(OutsideDirectory, ApplicationDirectory / "OldLink", EFileAttrib_Directory, ESymbolicLinkFlag_None);

		auto Installed = fg_AppManager_ReplaceApplicationFiles
			(
				ApplicationDirectory
				, SourceDirectory
				, {"Old.txt", "OldLink", "Linked/Data.txt"}
				, {"Linked", "Linked/New.txt", "Top.txt", "Removed.txt"}
			)
		;
		DMibExpect(Installed, ==, fg_CreateVector<CStr>("Linked", "Linked/New.txt", "Top.txt"));

		{
			DMibTestPath("Old Files");

			DMibExpectFalse(CFile::fs_FileExists(ApplicationDirectory / "Old.txt"));
			DMibExpectFalse(CFile::fs_FileExists(ApplicationDirectory / "OldLink", EFileAttrib_Link));
			DMibExpectTrue(CFile::fs_FileExists(OutsideDirectory / "Data.txt", EFileAttrib_File));
		}

		{
			DMibTestPath("New Files");

			DMibExpectFalse(CFile::fs_FileExists(ApplicationDirectory / "Linked", EFileAttrib_Link));
			DMibExpect(CFile::fs_ReadStringFromFile(ApplicationDirectory / "Linked/New.txt"), ==, "New");
			DMibExpect(CFile::fs_ReadStringFromFile(ApplicationDirectory / "Top.txt"), ==, "Top");
			DMibExpectFalse(CFile::fs_FileExists(OutsideDirectory / "New.txt"));
		}

		{
			DMibTestPath("Unpack Below Link");

			CStr UnpackDirectory = ApplicationDirectory / "TempVersion/Unpack";
			CFile::fs_CreateDirectory(UnpackDirectory);
			CFile::fs_CreateSymbolicLink(OutsideDirectory, UnpackDirectory / "Linked", EFileAttrib_Directory, ESymbolicLinkFlag_None);

			DMibExpectException
				(
					fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, UnpackDirectory, {}, {"Linked/Data.txt"})
					, DMibErrorInstance("The unpacked application file 'Linked/Data.txt' is below a link")
				)
			;

			DMibExpectTrue(CFile::fs_FileExists(OutsideDirectory / "Data.txt", EFileAttrib_File));
			DMibExpectFalse(CFile::fs_FileExists(ApplicationDirectory / "Linked/Data.txt"));
		}

		{
			DMibTestPath("Unpack Root Below Link");

			CFile::fs_DeleteFile(ApplicationDirectory / "TempVersion/Unpack/Linked");
			CFile::fs_DeleteDirectoryRecursive(ApplicationDirectory / "TempVersion");
			CFile::fs_CreateDirectory(OutsideDirectory / "Unpack");
			CFile::fs_WriteStringToFile(OutsideDirectory / "Unpack/Secret.txt", "Secret", false);
			CFile::fs_CreateSymbolicLink(OutsideDirectory, ApplicationDirectory / "TempVersion", EFileAttrib_Directory, ESymbolicLinkFlag_None);

			DMibExpectException
				(
					fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, ApplicationDirectory / "TempVersion/Unpack", {}, {"Secret.txt"})
					, DMibErrorInstance("The unpacked application file 'Secret.txt' is below a link")
				)
			;

			DMibExpectTrue(CFile::fs_FileExists(OutsideDirectory / "Unpack/Secret.txt", EFileAttrib_File));
			DMibExpectFalse(CFile::fs_FileExists(ApplicationDirectory / "Secret.txt"));
		}

		{
			DMibTestPath("Aborted Replacement");

			CStr AbortSource = RootDirectory / "AbortSource";
			CFile::fs_CreateDirectory(AbortSource);
			CFile::fs_WriteStringToFile(AbortSource / "Aborted.txt", "New", false);

			NAtomic::TCAtomic<bool> bAbort(true);
			DMibExpectException
				(
					fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, AbortSource, {"Top.txt"}, {"Aborted.txt"}, &bAbort)
					, DMibErrorInstance("The replacement of the application files was aborted")
				)
			;

			DMibExpect(CFile::fs_ReadStringFromFile(ApplicationDirectory / "Top.txt"), ==, "Top");
			DMibExpectFalse(CFile::fs_FileExists(ApplicationDirectory / "Aborted.txt"));
		}

		{
			DMibTestPath("Empty Directories");

			CStr EmptySource = RootDirectory / "EmptySource";
			CFile::fs_CreateDirectory(EmptySource / "Empty");
			CFile::fs_CreateDirectory(EmptySource / "InTheWay");
			CFile::fs_WriteStringToFile(ApplicationDirectory / "InTheWay", "Application", false);

			DMibExpect(fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, EmptySource, {}, {"Empty"}), ==, fg_CreateVector<CStr>("Empty"));
			DMibExpectTrue(CFile::fs_FileExists(ApplicationDirectory / "Empty", EFileAttrib_Directory));

			DMibExpectException
				(
					fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, EmptySource, {}, {"InTheWay"})
					, DMibErrorInstance("The application file 'InTheWay' is where the update has a directory")
				)
			;
			DMibExpect(CFile::fs_ReadStringFromFile(ApplicationDirectory / "InTheWay"), ==, "Application");
		}

#	ifndef DPlatformFamily_Windows
		{
			DMibTestPath("Empty Directory Permissions");

			CStr PrivateSource = RootDirectory / "PrivateSource";
			CFile::fs_CreateDirectory(PrivateSource / "Private");
			CFile::fs_SetAttributes(PrivateSource / "Private", EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute);

			DMibExpect(fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, PrivateSource, {}, {"Private"}), ==, fg_CreateVector<CStr>("Private"));

			DMibExpect
				(
					CFile::fs_GetAttributes(ApplicationDirectory / "Private") & EFileAttrib_AllUnixPermissions
					, ==
					, EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute
				)
			;
		}

		{
			DMibTestPath("Kept Directory Permissions");

			constexpr EFileAttrib c_Private = EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute;
			constexpr EFileAttrib c_Public = c_Private | EFileAttrib_GroupRead | EFileAttrib_GroupExecute | EFileAttrib_EveryoneRead | EFileAttrib_EveryoneExecute;

			CStr PublicSource = RootDirectory / "PublicSource";
			CFile::fs_CreateDirectory(PublicSource / "Data");
			CFile::fs_CreateDirectory(PublicSource / "EmptyData");
			CFile::fs_SetAttributes(PublicSource / "Data", EFileAttrib_UnixAttributesValid | c_Public);
			CFile::fs_SetAttributes(PublicSource / "EmptyData", EFileAttrib_UnixAttributesValid | c_Public);

			CFile::fs_CreateDirectory(ApplicationDirectory / "Data");
			CFile::fs_WriteStringToFile(ApplicationDirectory / "Data/Database", "Data", false);
			CFile::fs_SetAttributes(ApplicationDirectory / "Data", EFileAttrib_UnixAttributesValid | c_Private);
			CFile::fs_CreateDirectory(ApplicationDirectory / "EmptyData");
			CFile::fs_SetAttributes(ApplicationDirectory / "EmptyData", EFileAttrib_UnixAttributesValid | c_Private);

			auto Installed = fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, PublicSource, {"Data", "EmptyData"}, {"Data", "EmptyData"});
			DMibExpect(Installed, ==, fg_CreateVector<CStr>("Data", "EmptyData"));

			DMibExpect(CFile::fs_GetAttributes(ApplicationDirectory / "Data") & EFileAttrib_AllUnixPermissions, ==, c_Private);
			DMibExpect(CFile::fs_ReadStringFromFile(ApplicationDirectory / "Data/Database"), ==, "Data");
			DMibExpect(CFile::fs_GetAttributes(ApplicationDirectory / "EmptyData") & EFileAttrib_AllUnixPermissions, ==, c_Private);
		}
#	endif

		{
			DMibTestPath("Empty Directory Below Link");

			CStr EmptySource = RootDirectory / "EmptyBelowLinkSource";
			CFile::fs_CreateDirectory(EmptySource / "LinkedParent/Empty");
			CFile::fs_WriteStringToFile(OutsideDirectory / "Empty", "Outside", false);
			CFile::fs_CreateSymbolicLink(OutsideDirectory, ApplicationDirectory / "LinkedParent", EFileAttrib_Directory, ESymbolicLinkFlag_None);

			DMibExpect(fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, EmptySource, {}, {"LinkedParent/Empty"}), ==, fg_CreateVector<CStr>("LinkedParent/Empty"));
			DMibExpectFalse(CFile::fs_FileExists(ApplicationDirectory / "LinkedParent", EFileAttrib_Link));
			DMibExpectTrue(CFile::fs_FileExists(ApplicationDirectory / "LinkedParent/Empty", EFileAttrib_Directory));
			DMibExpect(CFile::fs_ReadStringFromFile(OutsideDirectory / "Empty"), ==, "Outside");
		}

		{
			DMibTestPath("Private Directories");

			CStr PrivateApplication = RootDirectory / "PrivateApp";
			CStr HomeSource = RootDirectory / "HomeSource";
			CStr LinkedHome = RootDirectory / "LinkedHome";
			CFile::fs_CreateDirectory(HomeSource / ".home/Config");
			CFile::fs_CreateDirectory(LinkedHome);
			CFile::fs_CreateDirectory(PrivateApplication / ".home");
			CFile::fs_WriteStringToFile(HomeSource / ".home/Seed.txt", "Seed", false);
			CFile::fs_WriteStringToFile(PrivateApplication / ".home/Old.txt", "Changed", false);

			TCVector<CStr> HomeFiles = {".home", ".home/Config", ".home/Seed.txt"};
			DMibExpect(fg_AppManager_ReplaceApplicationFiles(PrivateApplication, HomeSource, {".home/Old.txt"}, HomeFiles), ==, HomeFiles);
			DMibExpect(CFile::fs_ReadStringFromFile(PrivateApplication / ".home/Seed.txt"), ==, "Seed");
			DMibExpect(CFile::fs_ReadStringFromFile(PrivateApplication / ".home/Old.txt"), ==, "Changed");

			{
				DMibTestPath("Other Type");

				CFile::fs_DeleteDirectoryRecursive(PrivateApplication / ".home/Config");
				CFile::fs_WriteStringToFile(PrivateApplication / ".home/Config", "Application", false);

				DMibExpect(fg_AppManager_ReplaceApplicationFiles(PrivateApplication, HomeSource, {}, {".home", ".home/Config"}), ==, fg_CreateVector<CStr>(".home"));
				DMibExpect(CFile::fs_ReadStringFromFile(PrivateApplication / ".home/Config"), ==, "Application");
			}

			{
				DMibTestPath("Linked");

				CFile::fs_DeleteDirectoryRecursive(PrivateApplication / ".home");
				CFile::fs_CreateSymbolicLink(LinkedHome, PrivateApplication / ".home", EFileAttrib_Directory, ESymbolicLinkFlag_None);
				CFile::fs_WriteStringToFile(HomeSource / ".home/Seed.txt", "Seed", false);

				DMibExpect(fg_AppManager_ReplaceApplicationFiles(PrivateApplication, HomeSource, {}, HomeFiles), ==, TCVector<CStr>());
				DMibExpectTrue(CFile::fs_FileExists(PrivateApplication / ".home", EFileAttrib_Link));
				DMibExpectFalse(CFile::fs_FileExists(LinkedHome / "Seed.txt"));

				CFile::fs_DeleteFile(PrivateApplication / ".home");
			}
		}

		{
			DMibTestPath("Directory Conflict Keeps Old Files");

			CStr ConflictSource = RootDirectory / "ConflictSource";
			CFile::fs_CreateDirectory(ConflictSource / "Blocked");
			CFile::fs_CreateDirectory(ConflictSource / "Nested");
			CFile::fs_WriteStringToFile(ConflictSource / "Nested/File.txt", "New", false);
			CFile::fs_WriteStringToFile(ApplicationDirectory / "Blocked", "Application", false);
			CFile::fs_WriteStringToFile(ApplicationDirectory / "Old.txt", "Old", false);

			DMibExpectException
				(
					fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, ConflictSource, {"Old.txt"}, {"Blocked"})
					, DMibErrorInstance("The application file 'Blocked' is where the update has a directory")
				)
			;
			DMibExpect(CFile::fs_ReadStringFromFile(ApplicationDirectory / "Old.txt"), ==, "Old");

			{
				DMibTestPath("Parent Of A File");

				CFile::fs_WriteStringToFile(ApplicationDirectory / "Nested", "Application", false);
				DMibExpectException
					(
						fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, ConflictSource, {"Old.txt"}, {"Nested/File.txt"})
						, DMibErrorInstance("The application file 'Nested' is where the update has a directory")
					)
				;
				DMibExpect(CFile::fs_ReadStringFromFile(ApplicationDirectory / "Old.txt"), ==, "Old");
			}

			{
				DMibTestPath("Old File Below A Link");

				// Cleanup must preserve the tracked path below a link even when that path has the same file identity as the conflicting
				// destination.
				CFile::fs_CreateDirectory(ConflictSource / "Real/Conflict");
				CFile::fs_WriteStringToFile(ConflictSource / "Real/Conflict/File.txt", "New", false);
				CFile::fs_CreateDirectory(ApplicationDirectory / "Real");
				CFile::fs_WriteStringToFile(ApplicationDirectory / "Real/Conflict", "Application", false);
				CFile::fs_CreateSymbolicLink(ApplicationDirectory / "Real", ApplicationDirectory / "LinkToReal", EFileAttrib_Directory, ESymbolicLinkFlag_None);

				DMibExpectException
					(
						fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, ConflictSource, {"Old.txt", "LinkToReal/Conflict"}, {"Real/Conflict/File.txt"})
						, DMibErrorInstance("The application file 'Real/Conflict' is where the update has a directory")
					)
				;
				DMibExpect(CFile::fs_ReadStringFromFile(ApplicationDirectory / "Old.txt"), ==, "Old");
			}
		}

		{
			DMibTestPath("Removed Entry Below An Application File");

			CStr RemovedSource = RootDirectory / "RemovedSource";
			CFile::fs_CreateDirectory(RemovedSource);
			CFile::fs_WriteStringToFile(ApplicationDirectory / "Removed", "Application", false);

			auto Installed = fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, RemovedSource, {}, {"Removed/File.txt"});
			DMibExpect(Installed.f_GetLen(), ==, 0u);
			DMibExpect(CFile::fs_ReadStringFromFile(ApplicationDirectory / "Removed"), ==, "Application");
		}

		{
			DMibTestPath("Staged Directory Replaced By Link");

			CStr LinkSource = RootDirectory / "StagedLinkSource";
			CFile::fs_CreateDirectory(LinkSource);
			CFile::fs_CreateDirectory(OutsideDirectory / "Shared");
			CFile::fs_WriteStringToFile(OutsideDirectory / "Shared/Other.txt", "Shared", false);
			CFile::fs_CreateSymbolicLink(OutsideDirectory / "Shared", LinkSource / "Assets", EFileAttrib_Directory, ESymbolicLinkFlag_None);

			auto Installed = fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, LinkSource, {}, {"Assets", "Assets/Default.txt", "Assets/Other.txt"});
			DMibExpect(Installed, ==, fg_CreateVector<CStr>("Assets"));
			DMibExpectTrue(CFile::fs_FileExists(ApplicationDirectory / "Assets", EFileAttrib_Link));
			DMibExpect(CFile::fs_ReadStringFromFile(OutsideDirectory / "Shared/Other.txt"), ==, "Shared");
			DMibExpectFalse(CFile::fs_FileExists(OutsideDirectory / "Shared/Default.txt"));

			{
				DMibTestPath("Over An Old Directory With Application Files");

				CStr OldDirectorySource = RootDirectory / "StagedLinkOverOldDirectorySource";
				CFile::fs_CreateDirectory(OldDirectorySource);
				CFile::fs_CreateSymbolicLink(OutsideDirectory / "Shared", OldDirectorySource / "Resources", EFileAttrib_Directory, ESymbolicLinkFlag_None);
				CFile::fs_CreateDirectory(ApplicationDirectory / "Resources");
				CFile::fs_WriteStringToFile(ApplicationDirectory / "Resources/Default.txt", "Old", false);
				CFile::fs_WriteStringToFile(ApplicationDirectory / "Resources/Cache", "Application", false);
				CFile::fs_CreateDirectory(ApplicationDirectory / "Resources/Plugins");
				CFile::fs_WriteStringToFile(ApplicationDirectory / "Resources/Plugins/Plugin.txt", "Old", false);
				CFile::fs_WriteStringToFile(ApplicationDirectory / "Resources/Plugins/Cache", "Application", false);

				// Package listings put directories after their children. Match that order when supplying the fixture's path list.
				NContainer::TCVector<CStr> Files = {"Resources/Default.txt", "Resources/Plugins/Plugin.txt", "Resources/Plugins", "Resources"};
				DMibExpectException
					(
						fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, OldDirectorySource, Files, Files)
						, DMibErrorInstance("The application directory 'Resources' is where the update has a file")
					)
				;
				DMibExpect(CFile::fs_ReadStringFromFile(ApplicationDirectory / "Resources/Default.txt"), ==, "Old");

				CFile::fs_DeleteFile(ApplicationDirectory / "Resources/Cache");

				{
					DMibTestPath("Nested");

					DMibExpectException
						(
							fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, OldDirectorySource, Files, Files)
							, DMibErrorInstance("The application directory 'Resources' is where the update has a file")
						)
					;
					DMibExpect(CFile::fs_ReadStringFromFile(ApplicationDirectory / "Resources/Plugins/Plugin.txt"), ==, "Old");
				}

				CFile::fs_DeleteFile(ApplicationDirectory / "Resources/Plugins/Cache");

				DMibExpect(fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, OldDirectorySource, Files, Files), ==, fg_CreateVector<CStr>("Resources"));
				DMibExpectTrue(CFile::fs_FileExists(ApplicationDirectory / "Resources", EFileAttrib_Link));
				DMibExpect(CFile::fs_ReadStringFromFile(OutsideDirectory / "Shared/Other.txt"), ==, "Shared");
			}
		}

		{
			DMibTestPath("Old File Spelled Otherwise");

			CStr CaseSource = RootDirectory / "CaseSource";
			CFile::fs_CreateDirectory(CaseSource / "Settings");
			CFile::fs_WriteStringToFile(CaseSource / "Settings/Default.json", "New", false);
			CFile::fs_WriteStringToFile(ApplicationDirectory / "settings", "Old", false);

			auto Installed = fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, CaseSource, {"settings"}, {"Settings/Default.json"});
			DMibExpect(Installed.f_GetLen(), ==, 1u);
			DMibExpect(CFile::fs_ReadStringFromFile(ApplicationDirectory / "Settings/Default.json"), ==, "New");
		}

		{
			DMibTestPath("Old File Spelled Otherwise Beyond ASCII");

			CStr CaseSource = RootDirectory / "UnicodeCaseSource";
			CFile::fs_CreateDirectory(CaseSource / "Åtgärder");
			CFile::fs_WriteStringToFile(CaseSource / "Åtgärder/Default.json", "New", false);
			CFile::fs_WriteStringToFile(ApplicationDirectory / "åtgärder", "Old", false);

			auto Installed = fg_AppManager_ReplaceApplicationFiles(ApplicationDirectory, CaseSource, {"åtgärder"}, {"Åtgärder/Default.json"});
			DMibExpect(Installed.f_GetLen(), ==, 1u);
			DMibExpect(CFile::fs_ReadStringFromFile(ApplicationDirectory / "Åtgärder/Default.json"), ==, "New");
		}
	};

	DMibTestSuite("Environment Socket Directory")
	{
		{
			DMibTestPath("Root Directory");

			auto Container = fg_AppManager_EnvironmentSocketDirectory("/opt/AppManager", "Env", true, false);
			DMibExpect(Container.m_SharedDirectory, ==, "/opt/AppManager/Sockets");
			DMibExpect(CFile::fs_GetPath(Container.m_EnvironmentDirectory), ==, Container.m_SharedDirectory);
			DMibExpect(Container.m_SocketDirectory, ==, Container.m_EnvironmentDirectory / "Socket");
			DMibExpect(Container.m_SocketPath, ==, Container.m_SocketDirectory / "Agent.socket");

			auto VM = fg_AppManager_EnvironmentSocketDirectory("/opt/AppManager", "Env", false, true);
			DMibExpect(VM.m_EnvironmentDirectory, ==, Container.m_EnvironmentDirectory);
			DMibExpect(VM.m_SocketDirectory, ==, VM.m_EnvironmentDirectory);

			auto Other = fg_AppManager_EnvironmentSocketDirectory("/opt/AppManager", "OtherEnv", false, false);
			DMibExpect(Other.m_EnvironmentDirectory, !=, VM.m_EnvironmentDirectory);
		}

		{
			DMibTestPath("Long Root Directory");

			CStr RootDirectory = "/opt";
			for (umint iComponent = 0; iComponent < 10; ++iComponent)
				RootDirectory = RootDirectory / "LongDirectoryName";

			auto AsRoot = fg_AppManager_EnvironmentSocketDirectory(RootDirectory, "Env", true, true);
			DMibExpect(AsRoot.m_SharedDirectory, ==, "/var/run/MalterlibAppManager");
			DMibExpect(CFile::fs_GetPath(AsRoot.m_EnvironmentDirectory), ==, AsRoot.m_SharedDirectory);

			auto AsOtherUser = fg_AppManager_EnvironmentSocketDirectory(RootDirectory, "Env", true, false);
			DMibExpect(AsOtherUser.m_SharedDirectory, ==, "");
			DMibExpect(AsOtherUser.m_SocketPath.f_GetLen(), <=, NSys::NNetwork::fg_GetMaxUnixSocketNameLength());

			CStr Parent = CFile::fs_GetPath(AsOtherUser.m_EnvironmentDirectory);
			DMibExpectTrue(Parent == CFile::fs_GetRawTemporaryDirectory() || Parent == "/tmp");
			DMibExpect(AsOtherUser.m_EnvironmentDirectory, !=, fg_AppManager_EnvironmentSocketDirectory(RootDirectory + "B", "Env", true, false).m_EnvironmentDirectory);
		}

		{
			DMibTestPath("Prepare");

			CStr RootDirectory = CFile::fs_GetProgramDirectory() / "AppManagerEnvironmentSocketDirectory";

			fg_TestAddCleanupPath(RootDirectory);

			if (CFile::fs_FileExists(RootDirectory))
				CFile::fs_DeleteDirectoryRecursive(RootDirectory);

			CAppManagerEnvironmentSocketDirectory Directory;
			Directory.m_SharedDirectory = RootDirectory / "Shared";
			Directory.m_EnvironmentDirectory = Directory.m_SharedDirectory / "Env";
			Directory.m_SocketDirectory = Directory.m_EnvironmentDirectory / "Socket";

			constexpr EFileAttrib c_Traversable = EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute | EFileAttrib_GroupExecute | EFileAttrib_EveryoneExecute;
			constexpr EFileAttrib c_Private = EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute;

			{
				DMibTestPath("Created");

				fg_AppManager_PrepareEnvironmentSocketDirectory(Directory);
				DMibExpect(CFile::fs_GetAttributes(Directory.m_SharedDirectory) & EFileAttrib_AllUnixPermissions, ==, c_Traversable);
				DMibExpect(CFile::fs_GetAttributes(Directory.m_EnvironmentDirectory) & EFileAttrib_AllUnixPermissions, ==, c_Private);
				DMibExpect(CFile::fs_GetAttributes(Directory.m_SocketDirectory) & EFileAttrib_AllUnixPermissions, ==, c_Traversable);
			}

			{
				DMibTestPath("Existing");

				CFile::fs_SetAttributes(Directory.m_EnvironmentDirectory, EFileAttrib_UnixAttributesValid | c_Traversable | EFileAttrib_GroupRead | EFileAttrib_EveryoneRead);
				fg_AppManager_PrepareEnvironmentSocketDirectory(Directory);
				DMibExpect(CFile::fs_GetAttributes(Directory.m_EnvironmentDirectory) & EFileAttrib_AllUnixPermissions, ==, c_Private);
			}

			{
				DMibTestPath("Link");

				CStr OutsideDirectory = RootDirectory / "Outside";
				CFile::fs_CreateDirectory(OutsideDirectory / "Socket");
				CFile::fs_SetAttributes(OutsideDirectory, EFileAttrib_UnixAttributesValid | c_Traversable | EFileAttrib_GroupRead | EFileAttrib_EveryoneRead);
				CFile::fs_DeleteDirectoryRecursive(Directory.m_EnvironmentDirectory);
				CFile::fs_CreateSymbolicLink(OutsideDirectory, Directory.m_EnvironmentDirectory, EFileAttrib_Directory, ESymbolicLinkFlag_None);

				DMibExpectException
					(
						fg_AppManager_PrepareEnvironmentSocketDirectory(Directory)
						, DMibErrorInstance("Environment socket directory '{}' is not a directory"_f << Directory.m_EnvironmentDirectory)
					)
				;
				DMibExpect(CFile::fs_GetAttributes(OutsideDirectory) & EFileAttrib_AllUnixPermissions, ==, c_Traversable | EFileAttrib_GroupRead | EFileAttrib_EveryoneRead);
			}
		}
	};
#endif

	DMibTestSuite("Docker Launch") -> TCFuture<void>
	{
#ifdef DPlatformFamily_Linux
		constexpr bool c_bSupportedHost = true;
#else
		constexpr bool c_bSupportedHost = false;
#endif
		if (!c_bSupportedHost)
		{
			DMibConOut("Docker Launch skipped: it needs a Linux host\n");
			co_return {};
		}

		// An explicitly supplied agent executable opts into the integration test. Treat an unavailable daemon as a test failure in that
		// case.
		CStr LinuxAgentExecutable = fg_GetSys()->f_GetEnvironmentVariable("MalterlibTestLinuxAgentExecutable");
		if (LinuxAgentExecutable.f_IsEmpty())
		{
			DMibConOut("Docker Launch skipped: MalterlibTestLinuxAgentExecutable does not name a Linux AppManager executable to run as the agent\n");
			co_return {};
		}

		{
			CProcessLaunchParams Params = CProcessLaunchParams::fs_LaunchExecutable("docker", {"version"}, CStr(), {});
			Params.m_bAllowExecutableLocate = true;
			Params.m_bMergeEnvironment = true;

			auto Result = co_await CProcessLaunchActor::fs_LaunchSimple(CProcessLaunchActor::CSimpleLaunch(Params, CProcessLaunchActor::ESimpleLaunchFlag_None)).f_Wrap();
			if (!Result)
				co_return DMibErrorInstance("Docker is not available: {}"_f << Result.f_GetExceptionStr());
			if (Result->m_ExitCode != 0)
				co_return DMibErrorInstance("Docker is not available: 'docker version' exited with {}: {}"_f << Result->m_ExitCode << CStr(Result->f_GetCombinedOut().f_Trim()));
		}

		// Require a local Docker daemon because the fixture shares the agent and data directories with the host.
		{
			CStr ProbeDirectory = CFile::fs_GetProgramDirectory() / "AppManagerEnvironmentDockerProbe";
			CStr ProbeFile = ProbeDirectory / "probe";

			NTest::fg_TestAddCleanupPath(ProbeDirectory);

			co_await
				(
					g_Dispatch / [ProbeDirectory, ProbeFile]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						if (CFile::fs_FileExists(ProbeDirectory, EFileAttrib_Directory))
							CFile::fs_DeleteDirectoryRecursive(ProbeDirectory, true);

						CFile::fs_CreateDirectory(ProbeDirectory);
						CFile::fs_WriteStringToFile(ProbeFile, "probe", false);
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out writing probe")
			;

			CProcessLaunchParams Params = CProcessLaunchParams::fs_LaunchExecutable
				(
					"docker"
					, {"run", "--rm", "--volume", "{}:{}"_f << ProbeDirectory << ProbeDirectory, "ubuntu:24.04", "cat", ProbeFile}
					, CStr()
					, {}
				)
			;
			Params.m_bAllowExecutableLocate = true;
			Params.m_bMergeEnvironment = true;

			auto Result = co_await CProcessLaunchActor::fs_LaunchSimple(CProcessLaunchActor::CSimpleLaunch(Params, CProcessLaunchActor::ESimpleLaunchFlag_None))
				.f_Timeout(300.0, "Timed out probing docker bind mount")
				.f_Wrap()
			;

			if (!Result)
				co_return DMibErrorInstance("The docker bind mount probe failed: {}"_f << Result.f_GetExceptionStr());
			if (Result->m_ExitCode != 0 || Result->f_GetStdOut().f_Trim() != "probe")
			{
				co_return DMibErrorInstance
					(
						"The docker daemon does not see the directories of this host through bind mounts: the probe exited with {}: {}"_f
						<< Result->m_ExitCode
						<< CStr(Result->f_GetCombinedOut().f_Trim())
					)
				;
			}
		}

		// Clean up as a container because an interrupted test can leave files owned by guest accounts.
		{
			CStr PreviousRoot = CFile::fs_GetProgramDirectory() / "AppManagerEnvironmentDockerTests";

			TCVector<CStr> DataDirectories = co_await
				(
					g_Dispatch / [PreviousRoot]() -> TCFuture<TCVector<CStr>>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						TCVector<CStr> Directories;
						if (!CFile::fs_FileExists(PreviousRoot, EFileAttrib_Directory))
							co_return fg_Move(Directories);

						for (auto &AppManagerDirectory : CFile::fs_FindFiles(PreviousRoot / "*", EFileAttrib_Directory, false, false))
						{
							for (auto &EnvironmentDirectory : CFile::fs_FindFiles(AppManagerDirectory / ".Environment/*", EFileAttrib_Directory, false, false))
							{
								if (CFile::fs_FileExists(EnvironmentDirectory / "Data/Root", EFileAttrib_Directory))
									Directories.f_Insert(EnvironmentDirectory / "Data");
							}
						}

						co_return fg_Move(Directories);
					}
				)
				.f_Timeout(g_Timeout, "Timed out finding earlier environment data")
			;

			for (auto &DataDirectory : DataDirectories)
			{
				CProcessLaunchParams Params = CProcessLaunchParams::fs_LaunchExecutable
					(
						"docker"
						, {"run", "--rm", "--user", "0:0", "--network", "none", "--volume", "{}:/Data"_f << DataDirectory, "--entrypoint", "rm", "ubuntu:24.04", "-rf", "/Data/Root"}
						, CStr()
						, {}
					)
				;
				Params.m_bAllowExecutableLocate = true;
				Params.m_bMergeEnvironment = true;

				auto Result = co_await CProcessLaunchActor::fs_LaunchSimple(CProcessLaunchActor::CSimpleLaunch(Params, CProcessLaunchActor::ESimpleLaunchFlag_None))
					.f_Timeout(300.0, "Timed out deleting earlier environment data")
				;
				if (Result.m_ExitCode != 0)
					co_return DMibErrorInstance("Failed to delete the earlier environment data '{}': {}"_f << DataDirectory << CStr(Result.f_GetCombinedOut().f_Trim()));
			}
		}

		CAppManagerTestHelper::EOption Options
			= CAppManagerTestHelper::EOption_EnableVersionManager
			| CAppManagerTestHelper::EOption_DisablePatchMonitoring
			| CAppManagerTestHelper::EOption_DisableDiskMonitoring
			| CAppManagerTestHelper::EOption_DisableApplicationStatusSensors
			| CAppManagerTestHelper::EOption_DisableEncryptionStatusSensors
		;

		if (fg_TestReportFlags() & ETestReportFlag_EnableLogs)
			Options |= CAppManagerTestHelper::EOption_EnableOtherOutput;

		CAppManagerTestHelper AppManagerTestHelper("AppManagerEnvironmentDockerTests", Options, g_Timeout);

		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(1);

		auto &AppManagerInfo = *AppManagerTestHelper.m_pState->m_AppManagerInfos.f_FindAny();
		auto &Interface = AppManagerInfo.m_Interface;

		auto fGetEnvironments = [&]() -> TCUnsafeFuture<TCMap<CStr, CAppManagerInterface::CEnvironmentInfo>>
			{
				co_return co_await Interface.f_CallActor(&CAppManagerInterface::f_GetEnvironments)().f_Timeout(g_Timeout, "Timed out enumerating environments");
			}
		;

		auto fGetContainers = [&]() -> TCUnsafeFuture<CStr>
			{
				CStr DataDirectory = AppManagerInfo.m_RootDirectory / ".Environment/DockerEnv/Data/Root";

				CProcessLaunchParams Params = CProcessLaunchParams::fs_LaunchExecutable
					(
						"docker"
						, {"ps", "--all", "--quiet", "--no-trunc", "--filter", "volume={}"_f << DataDirectory}
						, CStr()
						, {}
					)
				;
				Params.m_bAllowExecutableLocate = true;
				Params.m_bMergeEnvironment = true;

				auto Result = co_await CProcessLaunchActor::fs_LaunchSimple(CProcessLaunchActor::CSimpleLaunch(Params, CProcessLaunchActor::ESimpleLaunchFlag_None))
					.f_Timeout(g_Timeout, "Timed out listing the containers")
				;
				if (Result.m_ExitCode != 0)
					co_return DMibErrorInstance("Failed to list the containers: {}"_f << CStr(Result.f_GetCombinedOut().f_Trim()));

				co_return CStr(Result.f_GetStdOut().f_Trim());
			}
		;

		{
			DMibTestPath("Pull Image");

			CProcessLaunchParams Params = CProcessLaunchParams::fs_LaunchExecutable("docker", {"pull", "ubuntu:24.04"}, CStr(), {});
			Params.m_bAllowExecutableLocate = true;
			Params.m_bMergeEnvironment = true;

			auto Result = co_await CProcessLaunchActor::fs_LaunchSimple(CProcessLaunchActor::CSimpleLaunch(Params, CProcessLaunchActor::ESimpleLaunchFlag_None))
				.f_Timeout(600.0, "Timed out pulling image")
			;
			DMibExpect(Result.m_ExitCode, ==, 0u);
		}

		{
			DMibTestPath("Install Agent Application");

			CStr AgentSourceDirectory = AppManagerTestHelper.f_RootDirectory() / "AgentSource";

			co_await
				(
					g_Dispatch / [AgentSourceDirectory, LinuxAgentExecutable, HostPlatform = AppManagerTestHelper.m_pState->m_PackageInfo.m_VersionID.m_Platform]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "AppManager";
						VersionInfo["Version"] = "master/1.0.0";
						VersionInfo["Platform"] = HostPlatform;

						CFile::fs_CreateDirectory(AgentSourceDirectory);
						CFile::fs_CopyFile(LinuxAgentExecutable, AgentSourceDirectory / "AppManager");
						CFile::fs_WriteStringToFile(AgentSourceDirectory / "AppManagerVersionInfo.json", VersionInfo.f_ToString());
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating agent source directory")
			;

			co_await AppManagerTestHelper.f_LaunchTool
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-add", "--from-file", AgentSourceDirectory, "--name", "Agent", "--settings-from-version-info=false"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding agent application")
			;
		}

		{
			DMibTestPath("Start Environment");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Container;
			Settings.m_ContainerRuntime = CStr("Docker");
			Settings.m_ContainerImage = CStr("ubuntu:24.04");
			Settings.m_AgentApplication = CStr("Agent");
			Settings.m_AutoStart = false;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("DockerEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStart)("DockerEnv").f_Timeout(300.0, "Timed out starting docker environment");

			auto Environments = co_await fGetEnvironments();
			auto pEnvironment = Environments.f_FindEqual("DockerEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			DMibExpect(pEnvironment->m_Status, ==, "Running");
		}

		{
			DMibTestPath("Stop Environment");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStop)("DockerEnv").f_Timeout(g_Timeout, "Timed out stopping environment");

			auto Environments = co_await fGetEnvironments();
			auto pEnvironment = Environments.f_FindEqual("DockerEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			DMibExpect(pEnvironment->m_Status, ==, "Stopped");
		}

		CStr Containers = co_await fGetContainers();
		DMibExpect(Containers, !=, "");

		{
			DMibTestPath("Change To Same Runtime");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_ContainerRuntime = CStr("");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentChangeSettings)("DockerEnv", Settings).f_Timeout(g_Timeout, "Timed out changing environment settings");
		}

		{
			DMibTestPath("Start Reuses Container");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStart)("DockerEnv").f_Timeout(300.0, "Timed out starting docker environment again");

			DMibExpect(co_await fGetContainers(), ==, Containers);
		}

		auto fDocker = [&](TCVector<CStr> _Arguments) -> TCUnsafeFuture<CStr>
			{
				CProcessLaunchParams Params = CProcessLaunchParams::fs_LaunchExecutable("docker", fg_Move(_Arguments), CStr(), {});
				Params.m_bAllowExecutableLocate = true;
				Params.m_bMergeEnvironment = true;

				auto Result = co_await CProcessLaunchActor::fs_LaunchSimple(CProcessLaunchActor::CSimpleLaunch(Params, CProcessLaunchActor::ESimpleLaunchFlag_None))
					.f_Timeout(g_Timeout, "Timed out running docker")
				;
				if (Result.m_ExitCode != 0)
					co_return DMibErrorInstance("Docker failed: {}"_f << CStr(Result.f_GetCombinedOut().f_Trim()));

				co_return CStr(Result.f_GetStdOut().f_Trim());
			}
		;

		{
			DMibTestPath("Replaced Container");

			CStr PackageDirectory = AppManagerTestHelper.f_RootDirectory() / "SleepPackage";
			co_await
				(
					g_Dispatch / [PackageDirectory, HostPlatform = AppManagerTestHelper.m_pState->m_PackageInfo.m_VersionID.m_Platform]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "Sleep";
						VersionInfo["Version"] = "master/1.0.0";
						VersionInfo["Platform"] = HostPlatform;

						CFile::fs_CreateDirectory(PackageDirectory);
						CFile::fs_WriteStringToFile(PackageDirectory / "SleepVersionInfo.json", VersionInfo.f_ToString());
						CFile::fs_WriteStringToFile(PackageDirectory / "Sleep.sh", "#!/bin/sh\nexec sleep 100000\n", false);
						CFile::fs_SetAttributes
							(
								PackageDirectory / "Sleep.sh"
								, CFile::fs_GetAttributes(PackageDirectory / "Sleep.sh") | EFileAttrib_UserExecute | EFileAttrib_UnixAttributesValid
							)
						;
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating package")
			;

			// The accounts are restored in the order of the names, so they get each other's numbers
			for (CStr Name : {"Second", "First"})
			{
				co_await AppManagerTestHelper.f_LaunchTool
					(
						AppManagerInfo.m_RootDirectory / "AppManager"
						,
						{
							"--application-add"
							, "--from-file"
							, PackageDirectory
							, "--name"
							, Name
							, "--settings-from-version-info=false"
							, "--executable"
							, "Sleep.sh"
							, "--run-as-user"
							, "mib" + Name.f_LowerCase()
							, "--run-as-group"
							, "mib" + Name.f_LowerCase()
							, "--launch-environment"
							, "DockerEnv"
						}
						, AppManagerInfo.m_RootDirectory
					)
					.f_Timeout(g_Timeout, "Timed out adding application")
				;
			}

			auto fGetOwner = [&](CStr _Name) -> TCUnsafeFuture<CStr>
				{
					co_return co_await fDocker({"exec", Containers, "stat", "-c", "%u:%g", CStr("/opt/Malterlib/Data/App") / _Name});
				}
			;

			CStr FirstOwner = co_await fGetOwner("First");
			CStr SecondOwner = co_await fGetOwner("Second");
			DMibExpect(FirstOwner, !=, "0:0");
			DMibExpect(SecondOwner, !=, "0:0");
			DMibExpect(FirstOwner, !=, SecondOwner);

			co_await fDocker({"exec", Containers, "touch", "/opt/Malterlib/Data/App/First/OwnedByRoot"});
			CStr FirstUser = co_await fDocker({"exec", Containers, "stat", "-c", "%U", "/opt/Malterlib/Data/App/First"});

			for (auto pName : {"First", "Second"})
				co_await Interface.f_CallActor(&CAppManagerInterface::f_Stop)(pName).f_Timeout(g_Timeout, "Timed out stopping application");
			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStop)("DockerEnv").f_Timeout(g_Timeout, "Timed out stopping environment");

			co_await fDocker({"rm", "--force", Containers});

			// Pretend that an earlier start was interrupted after it had given a temporary owner to one of the files
			{
				CStr FirstUserID = FirstOwner.f_Left(FirstOwner.f_FindChar(':'));
				CStr Change
					= "{{\"Change\": {{\"HasTemporaryIDs\": false, \"Groups\": [], \"Users\": [{{\"Name\": \"{}\", \"Old\": {}, \"Temporary\": 60200, \"New\": {}}]},"_f
					<< FirstUser
					<< FirstUserID
					<< FirstUserID
				;
				co_await fDocker
					(
						{
							"run"
							, "--rm"
							, "--volume"
							, "{}:/Data"_f << (AppManagerInfo.m_RootDirectory / ".Environment/DockerEnv/Data/Root")
							, "ubuntu:24.04"
							, "sh"
							, "-c"
							, "chown 60200 /Data/App/First/Sleep.sh && sed -i \"1s/.*/$1/\" /Data/ApplicationAccounts.json"
							, "sh"
							, Change
						}
					)
				;
			}

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStart)("DockerEnv").f_Timeout(300.0, "Timed out starting docker environment again");
			Containers = co_await fGetContainers();
			DMibAssert(Containers, !=, "");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_Start)("Second").f_Timeout(g_Timeout, "Timed out starting application");
			DMibExpect(co_await fGetOwner("Second"), ==, FirstOwner);
			DMibExpect(co_await fGetOwner("First"), ==, SecondOwner);
			DMibExpect(co_await fGetOwner("First/Sleep.sh"), ==, SecondOwner);
			DMibExpect(co_await fGetOwner("First/OwnedByRoot"), ==, "0:0");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_Start)("First").f_Timeout(g_Timeout, "Timed out starting application");
			CStr RootFileOwner = co_await fGetOwner("First/OwnedByRoot");
			DMibExpect(RootFileOwner, ==, "0:0");

			for (auto pName : {"First", "Second"})
			{
				co_await Interface.f_CallActor(&CAppManagerInterface::f_Remove)
					(pName, CAppManagerInterface::CApplicationRemove{.m_bDeleteApplicationData = true})
					.f_Timeout(g_Timeout, "Timed out removing application")
				;
			}
		}

		{
			DMibTestPath("Container Of Someone Else");

			CStr Name = co_await fDocker({"container", "inspect", "--format", "{{.Name}}", Containers});
			DMibAssertTrue(Name.f_StartsWith("/") && Name.f_Find("DockerEnv") >= 0);
			CStr ForeignName = Name.f_Extract(1).f_Replace("DockerEnv", "ForeignEnv");

			// Remove only what an interrupted run of this test left
			CStr Label = "malterlib.test.foreign={}"_f << ForeignName;
			for (auto &Container : (co_await fDocker({"ps", "--all", "--quiet", "--filter", "label={}"_f << Label})).f_SplitLine())
			{
				if (!Container.f_IsEmpty())
					co_await fDocker({"rm", "--force", Container});
			}

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Container;
			Settings.m_ContainerImage = CStr("ubuntu:24.04");
			Settings.m_AgentApplication = CStr("Agent");
			Settings.m_AutoStart = false;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("ForeignEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			// The environment has had a container of its own, so its removal looks for one
			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStart)("ForeignEnv").f_Timeout(300.0, "Timed out starting docker environment");
			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStop)("ForeignEnv").f_Timeout(g_Timeout, "Timed out stopping environment");
			co_await fDocker({"rm", "--force", ForeignName});
			CStr ForeignContainer = co_await fDocker({"create", "--name", ForeignName, "--label", Label, "ubuntu:24.04", "true"});

			auto StartResult = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStart)("ForeignEnv").f_Timeout(300.0, "Timed out starting docker environment").f_Wrap();
			DMibAssertFalse(StartResult);
			DMibExpectTrue(StartResult.f_GetExceptionStr().f_Find("was not created by this AppManager") >= 0);
			DMibExpect(co_await fDocker({"container", "inspect", "--format", "{{.Id}}", ForeignName}), ==, ForeignContainer);

			// The container of someone else doesn't keep the environment from being removed
			co_await AppManagerTestHelper.f_LaunchTool
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--environment-remove", "--name", "ForeignEnv", "--delete-application-data"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing environment")
			;
			CStr KeptContainer = co_await fDocker({"container", "inspect", "--format", "{{.Id}}", ForeignName});
			DMibExpect(KeptContainer, ==, ForeignContainer);
			co_await fDocker({"rm", "--force", ForeignContainer});
		}

		{
			DMibTestPath("Image Not Available");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Container;
			Settings.m_ContainerImage = CStr("localhost:1/missing:none");
			Settings.m_AgentApplication = CStr("Agent");
			Settings.m_AutoStart = false;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("MissingImageEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			auto StartResult = co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStart)
				("MissingImageEnv")
				.f_Timeout(300.0, "Timed out starting docker environment")
				.f_Wrap()
			;
			DMibAssertFalse(StartResult);
			DMibExpectTrue(StartResult.f_GetExceptionStr().f_Find("localhost:1/missing") >= 0)(StartResult.f_GetExceptionStr());

			co_await AppManagerTestHelper.f_LaunchTool
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--environment-remove", "--name", "MissingImageEnv", "--delete-application-data"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing environment")
			;

			DMibExpectFalse(CFile::fs_FileExists(AppManagerInfo.m_RootDirectory / ".Environment/MissingImageEnv"));
		}

		{
			DMibTestPath("Stop Cancels Image Pull");

			// Hold the registry connection without replying to simulate a stalled image pull.
			NNetwork::CNetAddress RegistryAddress = NNetwork::CSocket::fs_ResolveAddress("127.0.0.1");
			RegistryAddress.f_SetPort(0);
			NNetwork::CSocket Registry;
			Registry.f_Listen(RegistryAddress, nullptr, NNetwork::ENetFlag_None);
			CStr RegistryName = "127.0.0.1:{}"_f << Registry.f_GetListenPort();

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_Container;
			Settings.m_ContainerImage = RegistryName + "/stalled:none";
			Settings.m_AgentApplication = CStr("Agent");
			Settings.m_AutoStart = false;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("StalledPullEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			// Keep the install waiting on startup while observing how stop cancels the pull.
			auto Install = AppManagerTestHelper.f_LaunchTool
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					,
					{
						"--application-add"
						, "--from-file"
						, AppManagerTestHelper.f_RootDirectory() / "AgentSource"
						, "--name"
						, "StalledApplication"
						, "--settings-from-version-info=false"
						, "--launch-environment"
						, "StalledPullEnv"
					}
					, AppManagerInfo.m_RootDirectory
				)
			;

			NNetwork::CSocket Pull;
			NTime::CStopwatch WaitTime(true);
			while (!Pull.f_IsValid() && WaitTime.f_GetTime() < g_Timeout)
			{
				Pull.f_Accept(&Registry, nullptr);
				if (!Pull.f_IsValid())
					co_await fg_Timeout(0.01);
			}
			DMibAssertTrue(Pull.f_IsValid());

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStop)("StalledPullEnv").f_Timeout(g_Timeout, "Timed out stopping environment");

			// A pull that fails independently would report the registry. Check that the stop ended the start instead.
			auto InstallResult = co_await fg_Move(Install).f_Timeout(g_Timeout, "Timed out waiting for the install").f_Wrap();
			DMibAssertFalse(InstallResult);
			DMibExpectTrue(InstallResult.f_GetExceptionStr().f_Find("aborted") >= 0)(InstallResult.f_GetExceptionStr());
			DMibExpectTrue(InstallResult.f_GetExceptionStr().f_Find(RegistryName) < 0)(InstallResult.f_GetExceptionStr());

			co_await AppManagerTestHelper.f_LaunchTool
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--environment-remove", "--name", "StalledPullEnv", "--delete-application-data"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing environment")
			;
		}

		{
			DMibTestPath("Remove Deleting Environment Data");

			CStr StorageDirectory = AppManagerInfo.m_RootDirectory / ".Environment/DockerEnv";
			DMibExpectTrue(CFile::fs_FileExists(StorageDirectory / "Data/Root/Agent", EFileAttrib_Directory));

			co_await AppManagerTestHelper.f_LaunchTool
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--environment-remove", "--name", "DockerEnv", "--delete-application-data"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing environment")
			;

			DMibExpectFalse(CFile::fs_FileExists(StorageDirectory));

			auto Environments = co_await fGetEnvironments();
			DMibExpectTrue(Environments.f_FindEqual("DockerEnv") == nullptr);

			DMibExpect(co_await fGetContainers(), ==, "");
		}

		co_return {};
	};

#ifndef DPlatformFamily_Windows
	DMibTestSuite("Extra Mount Paths")
	{
		auto fAccepts = [](CStr const &_GuestPath) -> bool
			{
				NAppManager::CEnvironmentSettings Settings;
				Settings.m_Type = CAppManagerInterface::EEnvironmentType_Container;
				Settings.m_ContainerImage = "ubuntu:24.04";
				Settings.m_AgentApplication = "Agent";
				Settings.m_ContainerExtraMounts["/opt/Host"] = _GuestPath;

				CStr Error;
				return Settings.f_Validate(Error);
			}
		;

		DMibExpectTrue(fAccepts("/opt/Host"));
		DMibExpectTrue(fAccepts("/opt/Malterlib/DataOther"));
		DMibExpectFalse(fAccepts("/opt/Malterlib/Data"));
		DMibExpectFalse(fAccepts("/opt/Malterlib/Data/App/TestApp:ro"));
		DMibExpectFalse(fAccepts("/opt/Other/../Malterlib/Agent/"));
		DMibExpectFalse(fAccepts("//opt//Malterlib/./Data"));
		DMibExpectFalse(fAccepts("opt/Host"));
	};
#endif

	DMibTestSuite("Shutdown Budget")
	{
		DMibExpect(fg_AppManager_ShutdownBudget(180.0), ==, 120.0);
		DMibExpect(fg_AppManager_ShutdownBudget(600.0), ==, 540.0);
		DMibExpect(fg_AppManager_ShutdownBudget(120.0), ==, 80.0);
		DMibExpect(fg_AppManager_ShutdownBudget(60.0), ==, 40.0);
	};

	DMibTestSuite("VM Launch") -> TCFuture<void>
	{
		DMibTestCategory("Provision Username")
		{
			DMibExpectTrue(fg_AppManager_IsValidVMProvisionUsername("admin"));
			DMibExpectTrue(fg_AppManager_IsValidVMProvisionUsername("_build-agent.2"));
			DMibExpectFalse(fg_AppManager_IsValidVMProvisionUsername(""));
			DMibExpectFalse(fg_AppManager_IsValidVMProvisionUsername("-oProxyCommand=touch /tmp/Owned;"));
			DMibExpectFalse(fg_AppManager_IsValidVMProvisionUsername("2admin"));
			DMibExpectFalse(fg_AppManager_IsValidVMProvisionUsername("admin@host"));
			DMibExpectFalse(fg_AppManager_IsValidVMProvisionUsername("ad min"));
			DMibExpectFalse(fg_AppManager_IsValidVMProvisionUsername("abcdefghijklmnopqrstuvwxyzabcdefg"));
		};

		// The fixture copies the supplied bundle and writes provisioning settings with Remote Login enabled for SSH setup.
		CStr GuestBundle = fg_GetSys()->f_GetEnvironmentVariable("MalterlibTestMacOSVMGuestBundle");
		CStr GuestUser = fg_GetSys()->f_GetEnvironmentVariable("MalterlibTestMacOSVMGuestUser");
		CStr GuestPassword = fg_GetSys()->f_GetEnvironmentVariable("MalterlibTestMacOSVMGuestPassword");
		if (GuestBundle.f_IsEmpty() || GuestUser.f_IsEmpty() || GuestPassword.f_IsEmpty())
		{
			DMibConOut
				(
					"VM Launch skipped: the fixture requires macOS and all three settings: MalterlibTestMacOSVMGuestBundle, MalterlibTestMacOSVMGuestUser "
					"and MalterlibTestMacOSVMGuestPassword\n"
				)
			;
			co_return {};
		}

#ifdef DPlatformFamily_macOS
		CAppManagerTestHelper::EOption Options
			= CAppManagerTestHelper::EOption_EnableVersionManager
			| CAppManagerTestHelper::EOption_DisablePatchMonitoring
			| CAppManagerTestHelper::EOption_DisableDiskMonitoring
			| CAppManagerTestHelper::EOption_DisableApplicationStatusSensors
			| CAppManagerTestHelper::EOption_DisableEncryptionStatusSensors
		;

		if (fg_TestReportFlags() & ETestReportFlag_EnableLogs)
			Options |= CAppManagerTestHelper::EOption_EnableOtherOutput;

		CAppManagerTestHelper AppManagerTestHelper("AppManagerEnvironmentVMTests", Options, g_Timeout);

		auto AsyncDestroy = co_await fg_AsyncDestroy(AppManagerTestHelper);

		co_await AppManagerTestHelper.f_Setup(1);

		auto &AppManagerInfo = *AppManagerTestHelper.m_pState->m_AppManagerInfos.f_FindAny();
		auto &Interface = AppManagerInfo.m_Interface;

		auto fGetEnvironments = [&]() -> TCUnsafeFuture<TCMap<CStr, CAppManagerInterface::CEnvironmentInfo>>
			{
				co_return co_await Interface.f_CallActor(&CAppManagerInterface::f_GetEnvironments)().f_Timeout(g_Timeout, "Timed out enumerating environments");
			}
		;

		{
			DMibTestPath("Install Agent Application");

			CStr AgentSourceDirectory = AppManagerTestHelper.f_RootDirectory() / "AgentSource";
			CStr AgentExecutable = AppManagerInfo.m_RootDirectory / "AppManager";

			co_await
				(
					g_Dispatch / [AgentSourceDirectory, AgentExecutable, HostPlatform = AppManagerTestHelper.m_pState->m_PackageInfo.m_VersionID.m_Platform]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CEJsonSorted VersionInfo;
						VersionInfo["Application"] = "AppManager";
						VersionInfo["Version"] = "master/1.0.0";
						VersionInfo["Platform"] = HostPlatform;

						CFile::fs_CreateDirectory(AgentSourceDirectory);
						CFile::fs_CopyFile(AgentExecutable, AgentSourceDirectory / "AppManager");
#	ifdef DMibLLVMSanitizerRuntime
						if (CStr Runtime = CFile::fs_GetPath(AgentExecutable) / DMibLLVMSanitizerRuntime; CFile::fs_FileExists(Runtime, EFileAttrib_File))
							CFile::fs_CopyFile(Runtime, AgentSourceDirectory / DMibLLVMSanitizerRuntime);
#	endif
						CFile::fs_WriteStringToFile(AgentSourceDirectory / "AppManagerVersionInfo.json", VersionInfo.f_ToString());
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating agent source directory")
			;

			co_await AppManagerTestHelper.f_LaunchTool
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--application-add", "--from-file", AgentSourceDirectory, "--name", "Agent", "--settings-from-version-info=false"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out adding agent application")
			;
		}

		{
			DMibTestPath("Place Image");

			// Clone the image so writes by the test guest leave the source image intact.
			CStr ImageDirectory = AppManagerInfo.m_RootDirectory / ".VMImages/TestImage";

			co_await
				(
					g_Dispatch / [ImageDirectory]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CFile::fs_CreateDirectory(CFile::fs_GetPath(ImageDirectory));
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out creating the image directory")
			;

			CProcessLaunchParams Params = CProcessLaunchParams::fs_LaunchExecutable("/bin/cp", {"-c", "-R", "-L", GuestBundle, ImageDirectory}, CStr(), {});
			auto Result = co_await CProcessLaunchActor::fs_LaunchSimple(CProcessLaunchActor::CSimpleLaunch(Params, CProcessLaunchActor::ESimpleLaunchFlag_None))
				.f_Timeout(600.0, "Timed out cloning the guest bundle")
			;
			DMibAssert(CStr(Result.f_GetCombinedOut().f_Trim()), ==, "");
			DMibAssert(Result.m_ExitCode, ==, 0u);

			CEJsonSorted Provisioning;
			Provisioning["Username"] = GuestUser;
			Provisioning["Password"] = GuestPassword;
			Provisioning["FullName"] = GuestUser;
			Provisioning["AutoLogin"] = true;
			Provisioning["EnableRemoteLogin"] = true;

			co_await
				(
					g_Dispatch / [ImageDirectory, Contents = Provisioning.f_ToString()]() -> TCFuture<void>
					{
						co_await ECoroutineFlag_CaptureExceptions;

						CFile::fs_WriteStringToFile(ImageDirectory / "Provisioning.json", Contents, false);
						co_return {};
					}
				)
				.f_Timeout(g_Timeout, "Timed out writing the image provisioning")
			;
		}

		{
			DMibTestPath("Start Environment");

			CAppManagerInterface::CEnvironmentSettings Settings;
			Settings.m_Type = CAppManagerInterface::EEnvironmentType_VM;
			Settings.m_VMImage = CStr("TestImage");
			Settings.m_AgentApplication = CStr("Agent");
			Settings.m_AutoStart = false;

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentAdd)("VMEnv", Settings).f_Timeout(g_Timeout, "Timed out adding environment");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStart)("VMEnv").f_Timeout(900.0, "Timed out starting VM environment");

			auto Environments = co_await fGetEnvironments();
			auto pEnvironment = Environments.f_FindEqual("VMEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			DMibExpect(pEnvironment->m_Status, ==, "Running");
		}

		{
			DMibTestPath("Stop Environment");

			co_await Interface.f_CallActor(&CAppManagerInterface::f_EnvironmentStop)("VMEnv").f_Timeout(300.0, "Timed out stopping environment");

			auto Environments = co_await fGetEnvironments();
			auto pEnvironment = Environments.f_FindEqual("VMEnv");
			DMibAssertTrue(pEnvironment != nullptr);
			DMibExpect(pEnvironment->m_Status, ==, "Stopped");
		}

		{
			DMibTestPath("Remove Deleting Environment Data");

			co_await AppManagerTestHelper.f_LaunchTool
				(
					AppManagerInfo.m_RootDirectory / "AppManager"
					, {"--environment-remove", "--name", "VMEnv", "--delete-application-data"}
					, AppManagerInfo.m_RootDirectory
				)
				.f_Timeout(g_Timeout, "Timed out removing environment")
			;

			auto Environments = co_await fGetEnvironments();
			DMibExpectTrue(Environments.f_FindEqual("VMEnv") == nullptr);
		}
#endif

		co_return {};
	};

#ifdef DPlatformFamily_macOS
	DMibTestSuite("VM Data Disk") -> TCFuture<void>
	{
		CStr Directory = CFile::fs_GetProgramDirectory() / "AppManagerVMDataDisk";
		fg_TestAddCleanupPath(Directory);

		TCActor<NAppManager::CProcessLauncherActor> Launcher = fg_ConstructActor<NAppManager::CProcessLauncherActor>();
		auto DestroyLauncher = co_await fg_AsyncDestroy(Launcher);

		CStr ImagePath = Directory / "DataDisk.img";
		auto fNotAborted = []
			{
				return g_ActorFunctor / []() -> TCFuture<void>
					{
						co_return {};
					}
				;
			}
		;
		auto fReadStart = [ImagePath]() -> TCUnsafeFuture<CByteVector>
			{
				co_return co_await
					(
						g_Dispatch / [ImagePath]
						{
							CFile File;
							File.f_Open(ImagePath, EFileOpen_Read | EFileOpen_ShareAll);
							CByteVector Start;
							Start.f_SetLen(1024 * 1024);
							File.f_Read(Start.f_GetArray(), Start.f_GetLen());

							return Start;
						}
					)
					.f_Timeout(g_Timeout, "Timed out reading the data disk")
				;
			}
		;

		co_await
			(
				g_Dispatch / [Directory]
				{
					if (CFile::fs_FileExists(Directory))
						CFile::fs_DeleteDirectoryRecursive(Directory);
				}
			)
			.f_Timeout(g_Timeout, "Timed out deleting an earlier data disk")
		;

		co_await NAppManager::fg_CreateEnvironmentVMDataDisk(Launcher, ImagePath, 8, fNotAborted()).f_Timeout(g_Timeout, "Timed out creating the data disk");
		CByteVector Created = co_await fReadStart();

		// A GUID partition table follows the first block
		DMibExpect(CStr((ch8 const *)Created.f_GetArray() + 512, 8), ==, "EFI PART");

		EFileAttrib Attributes = co_await
			(
				g_Dispatch / [ImagePath]
				{
					return CFile::fs_GetAttributes(ImagePath);
				}
			)
			.f_Timeout(g_Timeout, "Timed out reading the attributes of the data disk")
		;
		DMibExpect(Attributes & (EFileAttrib_GroupRead | EFileAttrib_EveryoneRead), ==, EFileAttrib_None);

		uint64 VolumeSize = co_await
			(
				g_Dispatch / [ImagePath]
				{
					return fg_GetAPFSContainerSize(ImagePath);
				}
			)
			.f_Timeout(g_Timeout, "Timed out reading the size of the volume")
		;
		DMibExpect(VolumeSize, >, uint64(7) * 1024 * 1024 * 1024);

		// An existing disk stays as it is. Formatting it again would give its partition table other random identifiers.
		co_await NAppManager::fg_CreateEnvironmentVMDataDisk(Launcher, ImagePath, 8, fNotAborted()).f_Timeout(g_Timeout, "Timed out checking the data disk");
		CByteVector Kept = co_await fReadStart();
		DMibExpectTrue(Kept == Created);

		{
			DMibTestPath("Checked By macOS");

			CStr CheckedPath = Directory / "Checked.img";
			CStr VolumePath = Directory / "Checked.volume";
			co_await NAppManager::fg_CreateEnvironmentVMDataDisk(Launcher, CheckedPath, 1, fNotAborted()).f_Timeout(g_Timeout, "Timed out creating the data disk");
			co_await
				(
					g_Dispatch / [CheckedPath, VolumePath]
					{
						fg_ExtractPartition(CheckedPath, VolumePath);
					}
				)
				.f_Timeout(g_Timeout, "Timed out reading the partition")
			;

			auto Check = co_await CProcessLaunchActor::fs_LaunchSimple
				(
					CProcessLaunchActor::CSimpleLaunch("/sbin/fsck_apfs", {"-n", VolumePath}, Directory, CProcessLaunchActor::ESimpleLaunchFlag_None)
				)
				.f_Timeout(g_Timeout, "Timed out checking the volume")
			;
			DMibExpect(Check.m_ExitCode, ==, 0u);

			TCVector<CStr> Files = co_await
				(
					g_Dispatch / [Directory]
					{
						return CFile::fs_FindFiles(Directory / "*", EFileAttrib_File);
					}
				)
				.f_Timeout(g_Timeout, "Timed out listing the data disks")
			;
			DMibExpect(Files.f_GetLen(), ==, 3u); // No file of the creation is left
		}

		{
			// Without time for a step, each copies one block. The checks are before the volume is created, before and after it is formatted, before each step,
			// and before the disk is flushed and published. So the fifth check comes within the range of data, and the last one before the disk is published.
			umint nChecks = co_await fg_CountDataDiskChecks(Directory / "Counted.img", 0.0).f_Timeout(g_Timeout, "Timed out creating the data disk");
			DMibAssertTrue(nChecks >= 9);

			umint nRangeChecks = co_await fg_CountDataDiskChecks(Directory / "CountedRanges.img", 1000.0).f_Timeout(g_Timeout, "Timed out creating the data disk");
			DMibExpect(nChecks, >, nRangeChecks);

			for (umint iFailing : {umint(1), umint(2), umint(3), umint(4), umint(5), nChecks - 1, nChecks})
			{
				DMibTestPath("Aborted In Check {}"_f << iFailing);

				TCSharedPointer<umint> pChecks = fg_Construct(umint(0));

				CStr AbortedDirectory = Directory / "Aborted";
				TCActor<CFixedVolumeLauncher> FixedLauncher = fg_Construct<CFixedVolumeLauncher>(AbortedDirectory / "DataDisk.img");
				auto DestroyFixedLauncher = co_await fg_AsyncDestroy(FixedLauncher);
				auto Aborted = co_await NAppManager::fg_CreateEnvironmentVMDataDisk
					(
						FixedLauncher
						, AbortedDirectory / "DataDisk.img"
						, 1
						, g_ActorFunctor / [pChecks, iFailing]() -> TCFuture<void>
						{
							if (++*pChecks == iFailing)
								co_return DMibErrorInstance("Not needed any more");

							co_return {};
						}
						, 0.0
					)
					.f_Timeout(g_Timeout, "Timed out aborting the creation of the data disk").f_Wrap()
				;
				DMibExpect(Aborted.f_GetExceptionStr(), ==, "Not needed any more");

				TCVector<CStr> Files = co_await
					(
						g_Dispatch / [AbortedDirectory]
						{
							return CFile::fs_FindFiles(AbortedDirectory / "*", EFileAttrib_File);
						}
					)
					.f_Timeout(g_Timeout, "Timed out listing the files of the aborted creation")
				;
				DMibExpect(Files.f_GetLen(), ==, 0u);
			}
		}

		co_return {};
	};
#endif

#ifdef DPlatformFamily_macOS
	DMibTestSuite("VM Window Host Configuration")
	{
		CStr RootDirectory = CFile::fs_GetProgramDirectory() / "AppManagerVMWindowHost";
		CStr ConfigPath = RootDirectory / "Window.json";

		fg_TestAddCleanupPath(RootDirectory);

		CFile::fs_CreateDirectory(RootDirectory);

		CFile::fs_WriteStringToFile(ConfigPath, "{", false);

		DMibExpect(NAppManager::fg_RunVMWindowHost(ConfigPath), ==, 1u);
		DMibExpectFalse(CFile::fs_FileExists(ConfigPath));
	};
#endif

	DMibTestSuite("Guest Text")
	{
		DMibExpect(fg_AppManager_SanitizeGuestText("Installing updates", 256), ==, "Installing updates");
		DMibExpect(fg_AppManager_SanitizeGuestText("Line\nTab\tEnd", 256), ==, "Line\nTab\tEnd");
		DMibExpect(fg_AppManager_SanitizeGuestText("Line\r\nEnd\r", 256), ==, "Line\nEnd?");
		DMibExpect(fg_AppManager_SanitizeGuestText("\x1B[2JCleared\rBack\x7F", 256), ==, "?[2JCleared?Back?");
		DMibExpect(fg_AppManager_SanitizeGuestText("C1 \xC2\x9B" "2J", 256), ==, "C1 ?2J");
		DMibExpect(fg_AppManager_SanitizeGuestText("\xC3\xA5\xC3\xA4", 256), ==, "\xC3\xA5\xC3\xA4");

		DMibExpect(fg_AppManager_SanitizeGuestText("ab\xC3\xA5", 3), ==, "ab");
		DMibExpect(fg_AppManager_SanitizeGuestText("abcdef", 3), ==, "abc");

		DMibExpect(fg_AppManager_SanitizeGuestError("ab\x1B" "defgh", 8), ==, "ab?defgh");
		DMibExpect(fg_AppManager_SanitizeGuestError("ab\x1B" "defghij\x1Blm", 8), ==, "ab\n...\nhij?lm");
		DMibExpect(fg_AppManager_SanitizeGuestError("abcdef\xC3\xA5" "12345", 8), ==, "ab\n...\n12345");
	};

	DMibTestSuite("Agent AutoUpdate Config")
	{
		CEJsonSortedYaml HostConfig;
		HostConfig["AutoUpdate"]["SecurityUpdates"] = true;
		HostConfig["AutoUpdate"]["AutomaticReboot"] = true;

		{
			DMibTestPath("Container");

			CStr Config = fg_AppManager_EnvironmentAgentAutoUpdateConfig(fg_AgentPatchesOS(CAppManagerInterface::EEnvironmentType_Container, false), HostConfig);
			DMibAssertFalse(Config.f_IsEmpty());

			auto Json = CEJsonSorted::fs_FromString(Config);
			DMibExpectTrue(Json.f_GetMemberValue("SecurityUpdates", false).f_Boolean());
			DMibExpectTrue(Json.f_GetMemberValue("AutomaticReboot", false).f_Boolean());
		}

		{
			DMibTestPath("VM");
			DMibExpectFalse(fg_AppManager_EnvironmentAgentAutoUpdateConfig(fg_AgentPatchesOS(CAppManagerInterface::EEnvironmentType_VM, false), HostConfig).f_IsEmpty());
		}

		{
			DMibTestPath("Local");
			DMibExpectTrue(fg_AppManager_EnvironmentAgentAutoUpdateConfig(fg_AgentPatchesOS(CAppManagerInterface::EEnvironmentType_Local, false), HostConfig).f_IsEmpty());
		}

		{
			DMibTestPath("Read Only Container");
			DMibExpectTrue(fg_AppManager_EnvironmentAgentAutoUpdateConfig(fg_AgentPatchesOS(CAppManagerInterface::EEnvironmentType_Container, true), HostConfig).f_IsEmpty());
		}

		{
			DMibTestPath("No AutoUpdate");
			DMibExpectTrue(fg_AppManager_EnvironmentAgentAutoUpdateConfig(fg_AgentPatchesOS(CAppManagerInterface::EEnvironmentType_Container, false), CEJsonSortedYaml()).f_IsEmpty());
		}
	};

	DMibTestSuite("Agent Automatic Reboot")
	{
		CEJsonSortedYaml RebootConfig;
		RebootConfig["AutoUpdate"]["SecurityUpdates"] = true;
		RebootConfig["AutoUpdate"]["AutomaticReboot"] = true;

		CEJsonSortedYaml NoRebootConfig;
		NoRebootConfig["AutoUpdate"]["SecurityUpdates"] = true;

		DMibExpectTrue(fg_AppManager_EnvironmentAgentAutomaticReboot(fg_AgentPatchesOS(CAppManagerInterface::EEnvironmentType_Container, false), RebootConfig));
		DMibExpectTrue(fg_AppManager_EnvironmentAgentAutomaticReboot(fg_AgentPatchesOS(CAppManagerInterface::EEnvironmentType_VM, false), RebootConfig));
		DMibExpectFalse(fg_AppManager_EnvironmentAgentAutomaticReboot(fg_AgentPatchesOS(CAppManagerInterface::EEnvironmentType_Container, true), RebootConfig));
		DMibExpectFalse(fg_AppManager_EnvironmentAgentAutomaticReboot(fg_AgentPatchesOS(CAppManagerInterface::EEnvironmentType_Local, false), RebootConfig));
		DMibExpectFalse(fg_AppManager_EnvironmentAgentAutomaticReboot(fg_AgentPatchesOS(CAppManagerInterface::EEnvironmentType_Container, false), NoRebootConfig));
		DMibExpectFalse(fg_AppManager_EnvironmentAgentAutomaticReboot(fg_AgentPatchesOS(CAppManagerInterface::EEnvironmentType_VM, false), CEJsonSortedYaml()));
	};

#ifndef DPlatformFamily_Windows
	DMibTestSuite("Container Pull Cancel") -> TCFuture<void>
	{
		CStr RootDirectory = CFile::fs_GetProgramDirectory() / "AppManagerContainerPull";
		CStr RuntimePath = RootDirectory / "docker";
		CStr StartedPath = RootDirectory / "Started";

		fg_TestAddCleanupPath(RootDirectory);

		co_await
			(
				g_Dispatch / [=]() -> TCFuture<void>
				{
					co_await ECoroutineFlag_CaptureExceptions;

					// Remove the start marker before running the fixture because a previous run can leave it behind.
					if (CFile::fs_FileExists(RootDirectory))
						CFile::fs_DeleteDirectoryRecursive(RootDirectory);

					CFile::fs_CreateDirectory(RootDirectory);
					CFile::fs_WriteStringToFile(RuntimePath, "#!/bin/bash\ntouch '{}'\nsleep 600\n"_f << StartedPath, false);
					CFile::fs_SetAttributes(RuntimePath, EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute);

					co_return {};
				}
			)
			.f_Timeout(g_Timeout, "Timed out creating the container runtime")
		;

		TCActor<NAppManager::CProcessLauncherActor> Launcher = fg_Construct();
		auto DestroyLauncher = co_await fg_AsyncDestroy(Launcher);

		NAppManager::CContainerOptions Options;
		Options.m_Runtime.m_Executable = RuntimePath;
		Options.m_Runtime.m_RootDirectory = RootDirectory;
		Options.m_EnvironmentName = "PullEnv";
		Options.m_Image = "ubuntu:24.04";
		Options.m_Launcher = Launcher;

		TCActor<NAppManager::CContainerActor> Container = fg_ConstructActor<NAppManager::CContainerActor>(fg_Move(Options));

		auto Pull = Container(&NAppManager::CContainerActor::f_PullImage).f_Call();

		NTime::CStopwatch WaitTime(true);
		while (!CFile::fs_FileExists(StartedPath) && WaitTime.f_GetTime() < g_Timeout)
			co_await fg_Timeout(0.01);

		DMibExpectTrue(CFile::fs_FileExists(StartedPath));

		co_await Container(&NAppManager::CContainerActor::f_CancelPull).f_Timeout(g_Timeout, "Timed out canceling the pull");

		auto PullResult = co_await fg_Move(Pull).f_Timeout(g_Timeout, "Timed out waiting for the canceled pull").f_Wrap();
		DMibAssertFalse(PullResult);
		DMibExpect(PullResult.f_GetExceptionStr(), ==, "The pull of image 'ubuntu:24.04' was canceled");

		co_return {};
	};
#endif

	DMibTestSuite("Container Arguments") -> TCFuture<void>
	{
		{
			DMibTestPath("Minimal");

			CAppManagerContainerLaunch Launch;
			Launch.m_ContainerName = "mib-env-TestEnv";
			Launch.m_Image = "ubuntu:24.04";
			Launch.m_Executable = "/opt/M/App/Agent/AppManager";
			Launch.m_Parameters = {"--daemon-run-standalone"};

			auto Arguments = fg_AppManager_BuildContainerRunArguments(Launch);
			TCVector<CStr> Expected =
				{
					"run"
					, "--name"
					, "mib-env-TestEnv"
					, "--interactive"
					, "--init"
					, "--user"
					, "0:0"
					, "--stop-timeout"
					, "80"
					, "--stop-signal"
					, "SIGTERM"
					, "--log-driver"
					, "local"
					, "--entrypoint"
					, "/opt/M/App/Agent/AppManager"
					, "ubuntu:24.04"
					, "--daemon-run-standalone"
				}
			;
			DMibExpect(Arguments, ==, Expected);
		}

		{
			DMibTestPath("Full");

			CAppManagerContainerLaunch Launch;
			Launch.m_ContainerName = "mib-env-TestEnv";
			Launch.m_Image = "ubuntu:24.04";
			Launch.m_bReadOnly = true;
			Launch.m_Network = "bridge";
			Launch.m_MemoryLimitMB = 512;
			Launch.m_CPULimit = 2.0;
			Launch.m_Mounts["/opt/M"] = "/opt/M";
			Launch.m_AddHosts["myhost"] = "host-gateway";
			Launch.m_PassEnvironment = {"MalterlibTestPassVariable"};
			Launch.m_WorkingDirectory = "/opt/M/Environment/TestEnv";
			Launch.m_ExtraArguments = {"--pull", "never"};
			Launch.m_Executable = "/opt/M/App/Agent/AppManager";
			Launch.m_Parameters = {"--daemon-run-standalone"};

			auto Arguments = fg_AppManager_BuildContainerRunArguments(Launch);
			TCVector<CStr> Expected =
				{
					"run"
					, "--name"
					, "mib-env-TestEnv"
					, "--interactive"
					, "--init"
					, "--user"
					, "0:0"
					, "--read-only"
					, "--tmpfs"
					, "/tmp"
					, "--network"
					, "bridge"
					, "--memory"
					, "512m"
					, "--cpus"
					, "2"
					, "--volume"
					, "/opt/M:/opt/M"
					, "--add-host"
					, "myhost:host-gateway"
					, "--env"
					, "MalterlibTestPassVariable"
					, "--workdir"
					, "/opt/M/Environment/TestEnv"
					, "--stop-timeout"
					, "80"
					, "--stop-signal"
					, "SIGTERM"
					, "--log-driver"
					, "local"
					, "--pull"
					, "never"
					, "--entrypoint"
					, "/opt/M/App/Agent/AppManager"
					, "ubuntu:24.04"
					, "--daemon-run-standalone"
				}
			;
			DMibExpect(Arguments, ==, Expected);
		}

		{
			DMibTestPath("Read-Only Mounts");

			CAppManagerContainerLaunch Launch;
			Launch.m_ContainerName = "mib-env-TestEnv";
			Launch.m_Image = "ubuntu:24.04";
			Launch.m_Mounts["/opt/M/Environment/TestEnv/Data/Root"] = "/opt/Malterlib/Data";
			Launch.m_ReadOnlyMounts["/opt/M/Environment/TestEnv/Agent"] = "/opt/Malterlib/Agent";
			Launch.m_Executable = "/opt/Malterlib/Agent/Current/AppManager";

			TCVector<CStr> ExpectedPrefix =
				{
					"run"
					, "--name"
					, "mib-env-TestEnv"
					, "--interactive"
					, "--init"
					, "--user"
					, "0:0"
					, "--volume"
					, "/opt/M/Environment/TestEnv/Data/Root:/opt/Malterlib/Data"
				}
			;

			TCVector<CStr> ExpectedSuffix =
				{
					"--entrypoint"
					, "/opt/Malterlib/Agent/Current/AppManager"
					, "ubuntu:24.04"
				}
			;

			{
				DMibTestPath("Docker");

				TCVector<CStr> Expected = ExpectedPrefix;
				Expected.f_Insert("--volume");
				Expected.f_Insert("/opt/M/Environment/TestEnv/Agent:/opt/Malterlib/Agent:ro");
				Expected.f_Insert("--stop-timeout");
				Expected.f_Insert("80");
				Expected.f_Insert("--stop-signal");
				Expected.f_Insert("SIGTERM");
				Expected.f_Insert("--log-driver");
				Expected.f_Insert("local");
				Expected.f_Insert(ExpectedSuffix);

				DMibExpect(fg_AppManager_BuildContainerRunArguments(Launch), ==, Expected);
			}

			{
				DMibTestPath("Apple Container");

				Launch.m_bAppleContainer = true;

				TCVector<CStr> Expected = ExpectedPrefix;
				Expected.f_Insert("--mount");
				Expected.f_Insert("type=bind,source=/opt/M/Environment/TestEnv/Agent,target=/opt/Malterlib/Agent,readonly");
				Expected.f_Insert(ExpectedSuffix);

				DMibExpect(fg_AppManager_BuildContainerRunArguments(Launch), ==, Expected);
			}
		}

		{
			DMibTestPath("Missing Container Errors");

			DMibExpectTrue(fg_AppManager_ContainerErrorReportsMissing("docker", "Error response from daemon: No such container: mib-env-TestEnv"));
			DMibExpectTrue(fg_AppManager_ContainerErrorReportsMissing("container", "Error: notFound: \"container not found: mib-env-TestEnv\""));
			DMibExpectFalse
				(
					fg_AppManager_ContainerErrorReportsMissing
					(
						"docker"
						, "Failed to initialize: unable to resolve docker endpoint: context \"missing\": context not found: open meta.json: no such file or directory"
					)
				)
			;
			DMibExpectFalse(fg_AppManager_ContainerErrorReportsMissing("container", "Error: internalError: \"failed to stop container\""));
		}

		{
			DMibTestPath("Data Delete Container Names");

			DMibExpect(fg_AppManager_DataDeleteContainerName("analytics"), !=, fg_AppManager_EnvironmentContainerName("analytics-data-delete"));
			DMibExpectFalse(fg_AppManager_DataDeleteContainerName("analytics").f_StartsWith(fg_AppManager_EnvironmentContainerName("")));
		}

		{
			DMibTestPath("Missing Volume Errors");

			DMibExpectTrue(fg_AppManager_ContainerVolumeErrorReportsMissing("docker", "Error response from daemon: get mib-env-TestEnv-data: no such volume"));
			DMibExpectTrue(fg_AppManager_ContainerVolumeErrorReportsMissing("docker", "Error: No such volume: mib-env-TestEnv-data"));
			DMibExpectTrue(fg_AppManager_ContainerVolumeErrorReportsMissing("container", "Error: notFound: \"volume not found: mib-env-TestEnv-data\""));
			DMibExpectTrue(fg_AppManager_ContainerVolumeErrorReportsMissing("container", "Error: volume not found: mib-env-TestEnv-data"));
			DMibExpectFalse(fg_AppManager_ContainerVolumeErrorReportsMissing("container", "Error: failed to delete one or more volumes: [\"mib-env-TestEnv-data\"]"));
			DMibExpectFalse(fg_AppManager_ContainerVolumeErrorReportsMissing("docker", "Error response from daemon: remove mib-env-TestEnv-data: volume is in use - [0123456789abcdef]"));
			DMibExpectFalse(fg_AppManager_ContainerVolumeErrorReportsMissing("docker", "Cannot connect to the Docker daemon at unix:///var/run/docker.sock. Is the docker daemon running?"));
		}

		co_return {};
	};

	DMibTestSuite("Apple Container Api Server Plist")
	{
		// A substituted value that contains another placeholder must remain literal.
		CStr Plist = fg_AppManager_BuildAppleContainerApiServerPlist("/Tools & <Dev>/bin/container-apiserver", "/opt/@LogRoot@/AppleContainer", "/Tools & <Dev>");

		DMibExpectTrue(Plist.f_StartsWith("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"));
		DMibExpectTrue
			(
				Plist.f_Find
				(
					"	<array>\n"
					"		<string>/Tools &amp; &lt;Dev>/bin/container-apiserver</string>\n"
					"		<string>start</string>\n"
					"	</array>\n"
				)
				>= 0
			)
		;
		DMibExpectTrue
			(
				Plist.f_Find
				(
					"		<key>CONTAINER_APP_ROOT</key>\n"
					"		<string>/opt/@LogRoot@/AppleContainer</string>\n"
					"		<key>CONTAINER_INSTALL_ROOT</key>\n"
					"		<string>/Tools &amp; &lt;Dev></string>\n"
					"		<key>CONTAINER_LOG_ROOT</key>\n"
					"		<string>/opt/@LogRoot@/AppleContainer/logs</string>\n"
				)
				>= 0
			)
		;
	};

	DMibTestSuite("Guest Deferral")
	{
		// Use whole seconds to keep the deadline arithmetic exact in the fixture.
		fp64 Start = 1000.0;
		auto fAt = [&](fp64 _Seconds)
			{
				return Start + _Seconds;
			}
		;
		constexpr fp64 c_Limit = CAppManagerGuestDeferral::mc_LimitSeconds;

		{
			DMibTestPath("Limited");

			CAppManagerGuestDeferral Deferral;
			DMibExpectFalse(Deferral.f_Defers(fAt(0)));

			Deferral.f_Update(true, fAt(0));
			DMibExpect(Deferral.f_End(), ==, fAt(c_Limit));
			DMibExpectTrue(Deferral.f_Defers(fAt(c_Limit - 1)));
			DMibExpectFalse(Deferral.f_Defers(fAt(c_Limit)));

			Deferral.f_Update(true, fAt(c_Limit + 10));
			DMibExpectFalse(Deferral.f_Defers(fAt(c_Limit + 10)));
		}

		{
			DMibTestPath("Toggling Continues");

			CAppManagerGuestDeferral Deferral;
			Deferral.f_Update(true, fAt(0));
			Deferral.f_Update(false, fAt(c_Limit - 10));
			DMibExpectFalse(Deferral.f_Defers(fAt(c_Limit - 10)));

			Deferral.f_Update(true, fAt(c_Limit - 5));
			DMibExpect(Deferral.f_End(), ==, fAt(c_Limit));
			DMibExpectTrue(Deferral.f_Defers(fAt(c_Limit - 5)));
			DMibExpectFalse(Deferral.f_Defers(fAt(c_Limit + 5)));

			Deferral.f_Update(false, fAt(c_Limit + 20));
			Deferral.f_Update(true, fAt(c_Limit + 30));
			DMibExpectFalse(Deferral.f_Defers(fAt(c_Limit + 30)));
		}

		{
			DMibTestPath("Quiet Period Resets");

			CAppManagerGuestDeferral Deferral;
			Deferral.f_Update(true, fAt(0));
			Deferral.f_Update(false, fAt(10));
			Deferral.f_Update(true, fAt(c_Limit + 10));
			DMibExpectTrue(Deferral.f_Defers(fAt(c_Limit + 10)));
			DMibExpectTrue(Deferral.f_Defers(fAt(c_Limit * 2 + 9)));
			DMibExpectFalse(Deferral.f_Defers(fAt(c_Limit * 2 + 10)));
		}
	};

	DMibTestSuite("Hosts File")
	{
		{
			DMibTestPath("Alias");
			DMibExpectTrue
				(
					fg_AppManager_HostsFileHasHostName
					(
						"127.0.0.1\tlocalhost\n"
						"127.0.1.1 Host-Env host-env.local\n"
						, "host-env"
					)
				)
			;
		}

		{
			DMibTestPath("Empty");
			DMibExpectFalse(fg_AppManager_HostsFileHasHostName("", "host-env"));
		}

		{
			DMibTestPath("Longer Name");
			DMibExpectFalse(fg_AppManager_HostsFileHasHostName("127.0.0.1 localhost host-env2\n", "host-env"));
		}

		{
			DMibTestPath("Address Only");
			DMibExpectFalse(fg_AppManager_HostsFileHasHostName("host-env localhost\n", "host-env"));
		}

		{
			DMibTestPath("Comment");
			DMibExpectFalse
				(
					fg_AppManager_HostsFileHasHostName
					(
						"# host-env\n"
						"127.0.0.1 localhost #host-env\n"
						, "host-env"
					)
				)
			;
		}

		{
			DMibTestPath("Name Before Comment");
			DMibExpectTrue(fg_AppManager_HostsFileHasHostName("127.0.0.1 host-env# Environment\n", "host-env"));
		}
	};

	DMibTestSuite("Environment Host Name")
	{
		{
			DMibTestPath("Plain");
			DMibExpect(fg_AppManager_EnvironmentHostName("Host", "Env"), ==, "Host-Env");
		}

		{
			DMibTestPath("Sanitized Names Stay Apart");

			CStr Dotted = fg_AppManager_EnvironmentHostName("Host", "api.blue");
			DMibExpectTrue(Dotted.f_StartsWith("Host-api-blue-"));
			DMibExpect(Dotted, !=, fg_AppManager_EnvironmentHostName("Host", "api-blue"));
		}

		{
			DMibTestPath("Long Computer Name");

			CStr Computer;
			for (umint iCharacter = 0; iCharacter < 45; ++iCharacter)
				Computer += "a";
			Computer += "-bcdefghijklmnop";

			CStr HostName = fg_AppManager_EnvironmentHostName(Computer, "Env");
			DMibExpect(HostName.f_GetLen(), <=, 63u);
			DMibExpectTrue(HostName.f_StartsWith(Computer.f_Left(45) + "-Env-"));
			DMibExpectFalse(HostName.f_StartsWith("-"));
			DMibExpectFalse(HostName.f_Find("--") >= 0);
		}

		{
			DMibTestPath("Shortened Computer Name Stays Apart");

			CStr Computer = "development-node-eu-west-01";
			CStr Short = fg_AppManager_EnvironmentHostName(Computer, "analytics-warehouse-us-east-prod-01");
			CStr Long = fg_AppManager_EnvironmentHostName(Computer, "eu-west-01-analytics-warehouse-us-east-prod-01");
			DMibExpect(Short, ==, "development-node-eu-west-01-analytics-warehouse-us-east-prod-01");
			DMibExpect(Short, !=, Long);
			DMibExpect(Long.f_GetLen(), <=, 63u);
		}

		{
			DMibTestPath("Hosts With Shortened Computer Names Stay Apart");

			CStr First = fg_AppManager_EnvironmentHostName("production-worker-us-east-001", "analytics-warehouse-us-east-prod-01");
			CStr Second = fg_AppManager_EnvironmentHostName("production-worker-us-east-002", "analytics-warehouse-us-east-prod-01");
			DMibExpectTrue(First.f_StartsWith("production-worker-analytics-"));
			DMibExpect(First, !=, Second);
			DMibExpect(First.f_GetLen(), <=, 63u);
		}

		{
			DMibTestPath("Long Environment Names Stay Apart");

			CStr Start;
			for (umint iCharacter = 0; iCharacter < 63; ++iCharacter)
				Start += "a";

			CStr First = fg_AppManager_EnvironmentHostName("Host", Start + ".first");
			CStr Second = fg_AppManager_EnvironmentHostName("Host", Start + ".second");
			DMibExpect(First, !=, Second);
			DMibExpect(First.f_GetLen(), <=, 63u);
			DMibExpect(Second.f_GetLen(), <=, 63u);
			DMibExpectTrue(First.f_StartsWith("Host-"));

			// Keep labels distinct for the fixture's colliding DJB2 inputs.
			DMibExpect(fg_AppManager_EnvironmentHostName("Host", Start + ".Aq"), !=, fg_AppManager_EnvironmentHostName("Host", Start + ".BP"));

			CStr Undotted = fg_AppManager_EnvironmentHostName("Host", Start);
			DMibExpect(Undotted.f_GetLen(), <=, 63u);
			DMibExpectTrue(Undotted.f_StartsWith("Host-"));
		}

		{
			DMibTestPath("Shared Host Name");
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--uts=host"}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--uts", "host"}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({}, "container:Other"));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--network=container:Other"}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--network", "container:Other"}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--net=container:Other"}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--network=name=container:Other"}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({}, "name=container:Other"));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--network=NAME=container:Other"}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--network=alias=a, name = container:Other"}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--network=\"name=container:Other\""}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--network=name=CONTAINER:Other"}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({}, "Name=Container:Other"));
			DMibExpectFalse(fg_AppManager_ContainerSharesHostName({}, "CONTAINER:Other"));
			DMibExpectFalse(fg_AppManager_ContainerSharesHostName({"--network=name=bridge,alias=container:Other"}, ""));
			DMibExpectFalse(fg_AppManager_ContainerSharesHostName({"--network=bridge"}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({}, "host"));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--network=host"}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--net", "host"}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--network=name=Host"}, ""));
			DMibExpectFalse(fg_AppManager_ContainerSharesHostName({}, "hostnet"));
			DMibExpectFalse(fg_AppManager_ContainerSharesHostName({"--uts", "private"}, "bridge"));

			DMibExpectFalse(fg_AppManager_ContainerSharesHostName({"--uts=host", "--uts="}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--uts=private", "--uts", "host"}, ""));
			DMibExpectFalse(fg_AppManager_ContainerSharesHostName({"--network=name=container:Other,name=bridge"}, ""));
			DMibExpectTrue(fg_AppManager_ContainerSharesHostName({"--network=name=bridge,name=container:Other"}, ""));
			DMibExpectFalse(fg_AppManager_ContainerSharesHostName({}, "name=container:Other,name=bridge"));
		}
	};
}

DMibTestRegister(CAppManager_Environment_Tests, Malterlib::Cloud);
