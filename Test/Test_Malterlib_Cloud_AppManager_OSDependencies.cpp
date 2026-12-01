// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Test_Malterlib_Cloud_AppManager.h"

struct CAppManager_OSDependencies_Tests : public NMib::NTest::CTest
{
	void f_DoTests();
};

void CAppManager_OSDependencies_Tests::f_DoTests()
{
	DMibTestSuite("Parse OS Release") -> TCFuture<void>
	{
		{
			DMibTestPath("Ubuntu");

			auto Identity = fg_AppManager_ParseOSRelease
				(
					"PRETTY_NAME=\"Ubuntu 24.04.1 LTS\"\n"
					"NAME=\"Ubuntu\"\n"
					"ID=ubuntu\n"
					"ID_LIKE=debian\n"
					"VERSION_ID=\"24.04\"\n"
				)
			;
			DMibExpect(Identity.m_ID, ==, "ubuntu");
			DMibExpect(Identity.m_Like.f_GetLen(), ==, 1u);
			DMibExpect(Identity.m_Like[0], ==, "debian");
		}

		{
			DMibTestPath("Quoted Multiple Like");

			auto Identity = fg_AppManager_ParseOSRelease
				(
					"ID=\"centos\"\n"
					"ID_LIKE=\"rhel fedora\"\n"
				)
			;
			DMibExpect(Identity.m_ID, ==, "centos");
			DMibExpect(Identity.m_Like.f_GetLen(), ==, 2u);
			DMibExpect(Identity.m_Like[0], ==, "rhel");
			DMibExpect(Identity.m_Like[1], ==, "fedora");
		}

		{
			DMibTestPath("Empty");

			auto Identity = fg_AppManager_ParseOSRelease("");
			DMibExpectTrue(Identity.m_ID.f_IsEmpty());
			DMibExpectTrue(Identity.m_Like.f_IsEmpty());
		}

		co_return {};
	};

	DMibTestSuite("Install Script") -> TCFuture<void>
	{
		TCMap<CStr, TCVector<CStr>> Dependencies;
		Dependencies["Ubuntu"] = fg_CreateVector<CStr>("libxml2", "curl");
		Dependencies["Linux"] = fg_CreateVector<CStr>("ca-certificates");
		Dependencies["macOS"] = fg_CreateVector<CStr>("openssl@3");

		{
			DMibTestPath("Ubuntu Apt");

			CStr Error;
			CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "ubuntu", .m_Like = {"debian"}}, Dependencies, Error);
			DMibExpectTrue(Error.f_IsEmpty());
			DMibExpectTrue(Script.f_Find("for Package in ca-certificates curl libxml2; do") >= 0);
			DMibExpectTrue(Script.f_Find("dpkg-query -W -f='${db:Status-Abbrev}${Architecture}|${Multi-Arch}|${Package}|${Provides}\\n'") >= 0);
			DMibExpectTrue(Script.f_Find("apt-get -o DPkg::Lock::Timeout=600 update") >= 0);
			DMibExpectTrue
				(
					Script.f_Find
					(
						"apt-get -o DPkg::Lock::Timeout=600 -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold install -y -qq "
						"--no-install-recommends --no-remove $Missing"
					)
					>= 0
				)
			;
			DMibExpectTrue(Script.f_Find("apt-mark showauto $Satisfying") >= 0);
			DMibExpectTrue(Script.f_Find("*/var/lib/apt/lists/lock*") >= 0);

			auto iInstall = Script.f_Find("install -y -qq");
			DMibExpectTrue(iInstall >= 0);
			DMibExpect(Script.f_Left(iInstall).f_FindReverse("apt-cache --all-names pkgnames \"$Name\" | grep -Fxq -- \"$Name\""), >, Script.f_Find("update -qq"));
		}

		{
			DMibTestPath("Debian Via Like");

			CStr Error;
			TCMap<CStr, TCVector<CStr>> LikeDependencies;
			LikeDependencies["debian"] = fg_CreateVector<CStr>("curl");

			CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "ubuntu", .m_Like = {"debian"}}, LikeDependencies, Error);
			DMibExpectTrue(Error.f_IsEmpty());
			DMibExpectTrue(Script.f_Find("for Package in curl; do") >= 0);
		}

		{
			DMibTestPath("Fedora Dnf");

			CStr Error;
			CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "fedora"}, Dependencies, Error);
			DMibExpectTrue(Error.f_IsEmpty());
			DMibExpectTrue(Script.f_Find("	dnf install -y ca-certificates") >= 0);
			DMibExpectTrue(Script.f_Find("	microdnf install -y ca-certificates") >= 0);
		}

		{
			DMibTestPath("Alpine Apk");

			CStr Error;
			CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "alpine"}, Dependencies, Error);
			DMibExpectTrue(Error.f_IsEmpty());
			DMibExpectTrue(Script.f_Find("apk add --no-cache ca-certificates") >= 0);
		}

		{
			DMibTestPath("Arch Pacman");

			CStr Error;
			CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "arch"}, Dependencies, Error);
			DMibExpectTrue(Error.f_IsEmpty());
			DMibExpectTrue(Script.f_Find("Missing=\"$(pacman -T ca-certificates || [ $? -eq 127 ])\"") >= 0);
			DMibExpectTrue(Script.f_Find("pacman -Syu --noconfirm --needed $Missing") >= 0);
		}

		{
			DMibTestPath("macOS Brew");

			CStr Error;
			CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "macos"}, Dependencies, Error);
			DMibExpectTrue(Error.f_IsEmpty());
			DMibExpectTrue(Script.f_Find("install openssl@3") >= 0);
			DMibExpectTrue(Script.f_Find("ca-certificates") < 0);
		}

		{
			DMibTestPath("No Match");

			CStr Error;
			TCMap<CStr, TCVector<CStr>> MacDependencies;
			MacDependencies["macOS"] = fg_CreateVector<CStr>("openssl@3");

			CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "ubuntu", .m_Like = {"debian"}}, MacDependencies, Error);
			DMibExpectTrue(Error.f_IsEmpty());
			DMibExpectTrue(Script.f_IsEmpty());
		}

		{
			DMibTestPath("Unknown Manager");

			CStr Error;
			CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "haiku"}, Dependencies, Error);
			DMibExpectFalse(Error.f_IsEmpty());
			DMibExpectTrue(Script.f_IsEmpty());
		}

		{
			DMibTestPath("Invalid Package Name");

			CStr Error;
			TCMap<CStr, TCVector<CStr>> BadDependencies;
			BadDependencies["Linux"] = fg_CreateVector<CStr>("curl; rm -rf /");

			CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "ubuntu", .m_Like = {"debian"}}, BadDependencies, Error);
			DMibExpectFalse(Error.f_IsEmpty());
			DMibExpectTrue(Script.f_IsEmpty());
		}

		{
			DMibTestPath("Apt Removal Suffix");

			CStr Error;
			TCMap<CStr, TCVector<CStr>> RemovalDependencies;
			RemovalDependencies["Linux"] = fg_CreateVector<CStr>("openssh-server-");

			CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "ubuntu", .m_Like = {"debian"}}, RemovalDependencies, Error);
			DMibExpectFalse(Error.f_IsEmpty());
			DMibExpectTrue(Script.f_IsEmpty());
		}

		co_return {};
	};

#ifndef DPlatformFamily_Windows
	DMibTestSuite("Apt Install Script")
	{
		CStr RootDirectory = CFile::fs_GetProgramDirectory() / "AppManagerAptInstallScript";
		CStr StubDirectory = RootDirectory / "Stubs";

		fg_TestAddCleanupPath(RootDirectory);

		if (CFile::fs_FileExists(RootDirectory))
			CFile::fs_DeleteDirectoryRecursive(RootDirectory);

		CFile::fs_CreateDirectory(StubDirectory);

		// The package tool stubs emit fixture output and record each invocation for assertions.
		auto fWriteStub = [&](CStr const &_Name, CStr const &_Body)
			{
				CStr Path = StubDirectory / _Name;
				CStr Stub = "#!/bin/sh\n"
					"echo \"{} $*\" >> '{}'\n"
					"{}"_f
					<< _Name
					<< (RootDirectory / "Log")
					<< _Body
				;
				CFile::fs_WriteStringToFile(Path, Stub, false);
				CFile::fs_SetAttributes(Path, EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute);
			}
		;

		fWriteStub("dpkg-query", "cat '{}'\n"_f << (RootDirectory / "Status"));
		fWriteStub
			(
				"apt-mark"
				, "if [ \"$1\" = showauto ]; then\n"
				"	cat '{}'\n"
				"fi\n"_f
				<< (RootDirectory / "Automatic")
			)
		;
		fWriteStub("apt-get", "");
		fWriteStub("apt-cache", "grep -Fx -- \"$3\" '{}' || true\n"_f << (RootDirectory / "Known"));
		fWriteStub
			(
				"dpkg"
				, "if [ \"$1\" = --print-architecture ]; then\n"
				"	echo amd64\n"
				"else\n"
				"	echo arm64\n"
				"fi\n"
			)
		;

		CFile::fs_WriteStringToFile
			(
				RootDirectory / "Known"
				, "missing\n"
				"other\n"
				, false
			)
		;

		auto fRun = [&](TCVector<CStr> const &_Packages, CStr const &_Status, CStr const &_Automatic, uint32 &o_ExitCode) -> CStr
			{
				CFile::fs_WriteStringToFile(RootDirectory / "Status", _Status, false);
				CFile::fs_WriteStringToFile(RootDirectory / "Automatic", _Automatic, false);
				CFile::fs_WriteStringToFile(RootDirectory / "Log", "", false);

				TCMap<CStr, TCVector<CStr>> Dependencies;
				Dependencies["Linux"] = _Packages;

				CStr Error;
				CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "ubuntu", .m_Like = {"debian"}}, Dependencies, Error);
				DMibAssertTrue(Error.f_IsEmpty());

				CStr StdOut;
				CStr StdErr;
				o_ExitCode = 1;
				CStr ShellScript = "PATH='{}':\"$PATH\"\n"
					"{}"_f
					<< StubDirectory
					<< Script
				;
				DMibAssertTrue(CProcessLaunch::fs_LaunchBlock("/bin/sh", fg_CreateVector<CStr>("-ec", ShellScript), StdOut, StdErr, o_ExitCode));

				return CFile::fs_ReadStringFromFile(RootDirectory / "Log");
			}
		;

		{
			DMibTestPath("Installed");

			uint32 ExitCode = 1;
			CStr Log = fRun
				(
					fg_CreateVector<CStr>("held", "libssl3:amd64", "automatic")
					, "hi amd64||held|\n"
					"ii amd64|same|libssl3|\n"
					"ii amd64||automatic|\n"
					"rc amd64||removed|\n"
					, "automatic\n"
					, ExitCode
				)
			;
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("apt-mark showauto automatic held libssl3\n") >= 0);
			DMibExpectTrue(Log.f_Find("apt-mark manual automatic\n") >= 0);
			DMibExpect(Log.f_Find("apt-get"), <, 0);
		}

		{
			DMibTestPath("Foreign Architecture");

			uint32 ExitCode = 1;
			CStr Log = fRun(fg_CreateVector<CStr>("missing", "other"), "ii arm64|same|missing|\nii arm64|foreign|other|\n", "", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("apt-mark showauto other:arm64\n") >= 0);
			DMibExpectTrue(Log.f_Find(" install -y -qq --no-install-recommends --no-remove missing\n") >= 0);
		}

		{
			DMibTestPath("Architecture All");

			uint32 ExitCode = 1;
			CStr Log = fRun(fg_CreateVector<CStr>("common:amd64"), "ii all|foreign|common|\n", "", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("apt-mark showauto common\n") >= 0);
			DMibExpect(Log.f_Find("apt-get"), <, 0);
		}

		{
			DMibTestPath("Virtual Provider");

			uint32 ExitCode = 1;
			CStr Log = fRun(fg_CreateVector<CStr>("virtual"), "ii amd64||provider|virtual (= 1.0), other\n", "provider\n", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("apt-mark showauto provider\n") >= 0);
			DMibExpectTrue(Log.f_Find("apt-mark manual provider\n") >= 0);
			DMibExpect(Log.f_Find("apt-get"), <, 0);
		}

		{
			DMibTestPath("Virtual Provider With Architecture");

			uint32 ExitCode = 1;
			CStr Log = fRun(fg_CreateVector<CStr>("libssl3:amd64", "common:amd64"), "ii amd64|same|libssl3t64|libssl3 (= 3.0)\nii all||commonall|common\n", "", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("apt-mark showauto commonall libssl3t64\n") >= 0);
			DMibExpect(Log.f_Find("apt-get"), <, 0);
		}

		{
			DMibTestPath("Missing");

			// The script checks exact bare package names but retains their architecture qualifiers for installation.
			uint32 ExitCode = 1;
			CStr Log = fRun(fg_CreateVector<CStr>("automatic", "missing:arm64", "other"), "ii amd64||automatic|\n", "automatic\n", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("apt-mark manual automatic\n") >= 0);
			DMibExpectTrue(Log.f_Find(" update -qq\n") >= 0);
			DMibExpectTrue(Log.f_Find(" install -y -qq --no-install-recommends --no-remove missing:arm64 other\n") >= 0);
			DMibExpectTrue(Log.f_Find("-o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold install ") >= 0);
		}

		{
			DMibTestPath("Unknown Architecture");

			uint32 ExitCode = 0;
			CStr Log = fRun(fg_CreateVector<CStr>("missing:sparc"), "", "", ExitCode);
			DMibExpect(ExitCode, !=, 0u);
			DMibExpect(Log.f_Find(" install "), <, 0);
		}

		{
			DMibTestPath("Unknown Name");

			uint32 ExitCode = 0;
			CStr Log = fRun(fg_CreateVector<CStr>("unknown"), "", "", ExitCode);
			DMibExpect(ExitCode, !=, 0u);
			DMibExpect(Log.f_Find(" install "), <, 0);
		}
	};
#endif

#ifdef DPlatformFamily_macOS
	DMibTestSuite("Brew Install Script")
	{
		CStr RootDirectory = CFile::fs_GetProgramDirectory() / "AppManagerBrewInstallScript";
		CStr StubDirectory = RootDirectory / "Stubs";

		fg_TestAddCleanupPath(RootDirectory);

		if (CFile::fs_FileExists(RootDirectory))
			CFile::fs_DeleteDirectoryRecursive(RootDirectory);

		CFile::fs_CreateDirectory(StubDirectory);

		// The brew stub records each invocation with the Homebrew settings it got. Its list fails for formulae named in Missing.
		CStr StubPath = StubDirectory / "brew";
		CStr Stub = "#!/bin/sh\n"
			"echo \"brew $* AutoUpdate=$HOMEBREW_NO_AUTO_UPDATE InstallUpgrade=$HOMEBREW_NO_INSTALL_UPGRADE\" >> '{}'\n"
			"if [ \"$1\" = list ]; then\n"
			"	shift 2\n"
			"	for Formula in \"$@\"; do\n"
			"		if grep -Fxq -- \"$Formula\" '{}'; then\n"
			"			exit 1\n"
			"		fi\n"
			"	done\n"
			"fi\n"_f
			<< (RootDirectory / "Log")
			<< (RootDirectory / "Missing")
		;
		CFile::fs_WriteStringToFile(StubPath, Stub, false);
		CFile::fs_SetAttributes(StubPath, EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute);

		auto fRun = [&](CStr const &_Missing, uint32 &o_ExitCode) -> CStr
			{
				CFile::fs_WriteStringToFile(RootDirectory / "Missing", _Missing, false);
				CFile::fs_WriteStringToFile(RootDirectory / "Log", "", false);

				TCMap<CStr, TCVector<CStr>> Dependencies;
				Dependencies["macOS"] = fg_CreateVector<CStr>("jq", "openssl@3");

				CStr Error;
				CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "macos"}, Dependencies, Error);
				DMibAssertTrue(Error.f_IsEmpty());

				CStr StdOut;
				CStr StdErr;
				o_ExitCode = 1;
				CStr ShellScript = "PATH='{}':\"$PATH\"\n"
					"{}"_f
					<< StubDirectory
					<< Script
				;
				DMibAssertTrue(CProcessLaunch::fs_LaunchBlock("/bin/sh", fg_CreateVector<CStr>("-ec", ShellScript), StdOut, StdErr, o_ExitCode));

				return CFile::fs_ReadStringFromFile(RootDirectory / "Log");
			}
		;

		{
			DMibTestPath("Installed");

			uint32 ExitCode = 1;
			CStr Log = fRun("", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("brew list --versions jq openssl@3 AutoUpdate=1 InstallUpgrade=1\n") >= 0);
			DMibExpect(Log.f_Find("brew install"), <, 0);
		}

		{
			DMibTestPath("Missing");

			uint32 ExitCode = 1;
			CStr Log = fRun("openssl@3\n", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("brew install jq openssl@3 AutoUpdate=1 InstallUpgrade=1\n") >= 0);
		}
	};
#endif

#ifdef DPlatformFamily_Linux
	DMibTestSuite("Low Port Executables To Grant")
	{
		CStr RootDirectory = CFile::fs_GetProgramDirectory() / "AppManagerLowPortExecutablesToGrant";
		CStr ApplicationDirectory = RootDirectory / "App";
		CStr ExecutablePath = ApplicationDirectory / "bin/Server";

		fg_TestAddCleanupPath(RootDirectory);

		if (CFile::fs_FileExists(RootDirectory))
			CFile::fs_DeleteDirectoryRecursive(RootDirectory);

		CFile::fs_CreateDirectory(ApplicationDirectory / "bin");
		CFile::fs_WriteStringToFile(ExecutablePath, "Installed", false);
		CFile::fs_WriteStringToFile(RootDirectory / "Other", "Other", false);

		CStr InstalledDigest = fg_AppManager_LowPortExecutableDigest(ExecutablePath);

		{
			DMibTestPath("Installed");
			DMibExpect(fg_AppManager_InstalledLowPortExecutablePath(ApplicationDirectory, "bin/Server", InstalledDigest), ==, ExecutablePath);
		}

		{
			DMibTestPath("Missing");
			DMibExpect(fg_AppManager_InstalledLowPortExecutablePath(ApplicationDirectory, "bin/Missing", InstalledDigest), ==, "");
		}

		{
			DMibTestPath("Changed");
			CFile::fs_WriteStringToFile(ExecutablePath, "Changed", false);
			DMibExpect(fg_AppManager_InstalledLowPortExecutablePath(ApplicationDirectory, "bin/Server", InstalledDigest), ==, "");
		}

		{
			DMibTestPath("Replaced");
			CFile::fs_DeleteFile(ExecutablePath);
			CFile::fs_RenameFile(RootDirectory / "Other", ExecutablePath);
			DMibExpect(fg_AppManager_InstalledLowPortExecutablePath(ApplicationDirectory, "bin/Server", InstalledDigest), ==, "");
		}

		{
			DMibTestPath("Restored");
			CFile::fs_WriteStringToFile(ExecutablePath, "Installed", false);
			DMibExpect(fg_AppManager_InstalledLowPortExecutablePath(ApplicationDirectory, "bin/Server", InstalledDigest), ==, ExecutablePath);
		}

		{
			DMibTestPath("FIFO");

			// A FIFO with no writer would block if the capability helper tried to hash it.
			CProcessLaunch::fs_LaunchTool("mkfifo", fg_CreateVector<CStr>(ApplicationDirectory / "bin/Pipe"));
			DMibExpect(fg_AppManager_InstalledLowPortExecutablePath(ApplicationDirectory, "bin/Pipe", InstalledDigest), ==, "");
		}
	};
#endif
}

DMibTestRegister(CAppManager_OSDependencies_Tests, Malterlib::Cloud);
