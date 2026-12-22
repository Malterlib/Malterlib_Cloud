// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Test/Exception>

#include "Test_Malterlib_Cloud_AppManager.h"

#ifndef DPlatformFamily_Windows
#	include <Mib/Core/PlatformSpecific/PosixUser>
#	include <unistd.h>
#endif

namespace
{
	fp64 g_Timeout = 120.0 * NMib::NTest::gc_TimeoutMultiplier;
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
			DMibTestPath("Update Deletes Files Of Previous Update");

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

							if (Version != "1.0.0")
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
				DMibTestPath("Forced Install Keeps The Home Directory From Updates");

				// The removal kept the files of the application, also those in its home directory
				CStr KeptData = ApplicationDirectory / ".home/Data.txt";

				// A package file whose name starts like the home directory is a package file of its own
				CStr PackageFile = ".home.toml";
				co_await
					(
						g_Dispatch / [KeptData, PackageFilePath = PackagesDirectory / "1.0.1" / PackageFile, ApplicationDirectory]
						{
							CFile::fs_CreateDirectory(CFile::fs_GetPath(KeptData));
							CFile::fs_WriteStringToFile(KeptData, "Kept");
							CFile::fs_WriteStringToFile(PackageFilePath, "Only in 1.0.1");

#ifndef DPlatformFamily_Windows
							CFile::fs_CreateSymbolicLink("Data.txt", CFile::fs_GetPath(PackageFilePath) / "Selected", EFileAttrib_File, ESymbolicLinkFlag_None);
							CFile::fs_WriteStringToFile(ApplicationDirectory / "Kept.txt", "Kept");
							CFile::fs_CreateSymbolicLink("Kept.txt", ApplicationDirectory / "Selected", EFileAttrib_File, ESymbolicLinkFlag_None);
#endif
						}
					)
					.f_Timeout(g_Timeout, "Timed out creating application files")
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

				auto [bDataKept, bExtraExists, bPackageFileExists] = co_await
					(
						g_Dispatch / [KeptData, ApplicationDirectory, PackageFile]()
						{
							return fg_Tuple
								(
									CFile::fs_FileExists(KeptData)
									, CFile::fs_FileExists(ApplicationDirectory / "Extra.txt")
									, CFile::fs_FileExists(ApplicationDirectory / PackageFile)
								)
							;
						}
					)
					.f_Timeout(g_Timeout, "Timed out reading application files")
				;
				DMibExpectTrue(bDataKept);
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

#ifndef DPlatformFamily_Windows
		{
			DMibTestPath("Linked Non-Executable");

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
		}
#endif

		{
			DMibTestPath("Concurrent Adds Of One Name");

			CAppManagerInterface::CApplicationAdd Add;
			CAppManagerInterface::CApplicationSettings Settings;

			auto [First, Second] = co_await
				(
					Interface.f_CallActor(&CAppManagerInterface::f_Add)("RaceApp", Add, Settings).f_Timeout(g_Timeout, "Timed out adding application")
					+ Interface.f_CallActor(&CAppManagerInterface::f_Add)("RaceApp", Add, Settings).f_Timeout(g_Timeout, "Timed out adding application")
				)
				.f_Wrap()
			;

			DMibExpect(umint(!!First) + umint(!!Second), ==, 1u);
		}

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

	DMibTestSuite("Application Owners Below Links")
	{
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
			CFile::fs_CreateSymbolicLink("Moved", LinkedApplicationDirectory, EFileAttrib_Directory, ESymbolicLinkFlag_None);

			CStr Group = CFile::fs_GetGroup(MovedDirectory);
			fg_AppManager_SetApplicationDirectoryOwners(LinkedApplicationDirectory, LinkedApplicationDirectory, {"A", "Linked/Sub"}, "", Group);

			DMibExpect(CFile::fs_GetGroup(MovedDirectory / "A"), ==, Group);
			DMibExpect(CFile::fs_GetGroup(MovedDirectory), ==, Group);
		}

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
#endif
}

DMibTestRegister(CAppManager_Environment_Tests, Malterlib::Cloud);
