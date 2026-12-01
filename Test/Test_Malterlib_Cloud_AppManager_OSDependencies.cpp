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

			auto iInstall = Script.f_Find("install -y -qq --no-install-recommends");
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
			DMibExpectTrue(Script.f_Find("Dnf=dnf\n") >= 0);
			DMibExpectTrue(Script.f_Find("	Dnf=microdnf\n") >= 0);
			DMibExpectTrue(Script.f_Find("\"$Dnf\" install -y ca-certificates\n") >= 0);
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
			DMibExpectTrue(Script.f_Find("Missing=\"$(pacman -T $(fTargets ca-certificates) || [ $? -eq 127 ])\"") >= 0);
			DMibExpectTrue(Script.f_Find("pacman -Syu --noconfirm\n") >= 0);
			DMibExpectTrue(Script.f_Find("pacman -S --noconfirm --needed $Missing") > Script.f_Find("pacman -Syu"));
			DMibExpectTrue(Script.f_Find("if ! Missing=\"$(pacman -T $(fTargets ca-certificates))\"; then") > Script.f_Find("pacman -Syu"));
		}

		{
			DMibTestPath("Arch Package With Repository");

			TCMap<CStr, TCVector<CStr>> QualifiedDependencies;
			QualifiedDependencies["arch"] = fg_CreateVector<CStr>("extra/jq");

			CStr Error;
			CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "arch"}, QualifiedDependencies, Error);
			DMibExpectTrue(Script.f_IsEmpty());
			DMibExpectTrue(Error.f_Find("extra/jq") >= 0);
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
		// The repair of apt finishes what dpkg couldn't configure. With Stale not empty it fails until the indexes were updated, as on indexes
		// that name versions the mirror no longer has.
		fWriteStub
			(
				"apt-get"
				, "case \" $* \" in\n"
				"	*\" update \"*) echo 1 > '{1}';;\n"
				"	*\" -f install \"*)\n"
				"		if [ -s '{2}' ] && [ ! -s '{1}' ]; then\n"
				"			echo 'E: Unable to fetch some archives' >&2\n"
				"			exit 100\n"
				"		fi\n"
				"		: > '{0}';;\n"
				"esac\n"_f
				<< (RootDirectory / "Audit")
				<< (RootDirectory / "Updated")
				<< (RootDirectory / "Stale")
			)
		;
		// The update journal of dpkg
		fWriteStub("ls", "cat '{}'\n"_f << (RootDirectory / "Journal"));
		fWriteStub("apt-cache", "grep -Fx -- \"$3\" '{}' || true\n"_f << (RootDirectory / "Known"));
		// The configuration that the recovery runs fails on the lock of another dpkg run as many times as Locked has lines, naming the apt-get
		// that holds it for a line that says owner, then fails on a dependency that isn't unpacked when Unmet has anything, and otherwise empties
		// the audit, as it finishes the packages
		fWriteStub
			(
				"dpkg"
				, "if [ \"$1\" = --print-architecture ]; then\n"
				"	echo amd64\n"
				"elif [ \"$1\" = --audit ]; then\n"
				"	cat '{0}'\n"
				"elif [ \"$1\" = --print-foreign-architectures ]; then\n"
				"	echo arm64\n"
				"elif [ \"$3\" = --configure ]; then\n"
				"	if [ -s '{1}' ]; then\n"
				"		Owner=\"$(head -n 1 '{1}')\"\n"
				"		sed -i.bak '1d' '{1}'\n"
				"		if [ \"$Owner\" = owner ]; then\n"
				"			echo 'dpkg: error: dpkg frontend lock was locked by /usr/bin/apt-get process with pid 1' >&2\n"
				"		else\n"
				"			echo 'dpkg: error: dpkg frontend lock was locked by another process with pid 1' >&2\n"
				"		fi\n"
				"		exit 2\n"
				"	fi\n"
				"	if [ -s '{2}' ]; then\n"
				"		echo 'dpkg: dependency problems prevent configuration of emacs-el:' >&2\n"
				"		exit 1\n"
				"	fi\n"
				"	: > '{0}'\n"
				"	: > '{3}'\n"
				"fi\n"_f
				<< (RootDirectory / "Audit")
				<< (RootDirectory / "Locked")
				<< (RootDirectory / "Unmet")
				<< (RootDirectory / "Journal")
			)
		;
		// The recovery waits for the lock of another dpkg run between its attempts
		fWriteStub("sleep", "");

		CFile::fs_WriteStringToFile
			(
				RootDirectory / "Known"
				, "missing\n"
				"other\n"
				, false
			)
		;

		// What dpkg --audit lists, which is the packages of an interrupted dpkg run
		CStr AuditOutput;
		// A line for each attempt of the recovery that finds the lock of another dpkg run
		CStr LockedOutput;
		// Not empty when the configuration of the recovery fails on a dependency that the ended run hadn't unpacked
		CStr UnmetOutput;
		// The entries of the update journal of dpkg, which an interrupted dpkg run can leave with an empty audit
		CStr JournalOutput;
		// Not empty when the repair of apt fails until the indexes were updated
		CStr StaleOutput;

		auto fRun = [&](TCVector<CStr> const &_Packages, CStr const &_Status, CStr const &_Automatic, uint32 &o_ExitCode) -> CStr
			{
				CFile::fs_WriteStringToFile(RootDirectory / "Audit", AuditOutput, false);
				CFile::fs_WriteStringToFile(RootDirectory / "Locked", LockedOutput, false);
				CFile::fs_WriteStringToFile(RootDirectory / "Unmet", UnmetOutput, false);
				CFile::fs_WriteStringToFile(RootDirectory / "Journal", JournalOutput, false);
				CFile::fs_WriteStringToFile(RootDirectory / "Stale", StaleOutput, false);
				CFile::fs_WriteStringToFile(RootDirectory / "Updated", "", false);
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
			DMibExpect(Log.f_Find("--configure -a"), <, 0);
		}

		{
			DMibTestPath("Interrupted Installation");

			// An installation that shutdown ended left dpkg interrupted, so the next installation finishes the configuration first, keeping the
			// locally edited configuration files without asking
			AuditOutput = "The following packages are only half configured, probably due to problems\nconfiguring them the first time.\n missing\n";
			auto ResetAudit = g_OnScopeExit / [&]
				{
					AuditOutput.f_Clear();
				}
			;

			uint32 ExitCode = 1;
			CStr Log = fRun(fg_CreateVector<CStr>("missing"), "iF amd64||missing|\n", "", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			aint iConfigure = Log.f_Find("dpkg --force-confdef --force-confold --configure -a\n");
			DMibExpect(iConfigure, >=, 0);
			aint iFix = Log.f_Find("apt-get -o DPkg::Lock::Timeout=600 -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold -f install -y -qq --no-remove\n");
			DMibExpect(iFix, >, iConfigure);
			DMibExpect(Log.f_Find(" install -y -qq --no-install-recommends --no-remove missing\n"), >, iFix);
		}

		{
			DMibTestPath("Repair When Every Declared Package Is Installed");

			// dpkg was interrupted in a package that no application declares, and the repair runs before the installation counts as done
			AuditOutput = "The following packages are only half configured, probably due to problems\nconfiguring them the first time.\n other\n";
			auto ResetAudit = g_OnScopeExit / [&]
				{
					AuditOutput.f_Clear();
				}
			;

			uint32 ExitCode = 1;
			CStr Log = fRun(fg_CreateVector<CStr>("missing"), "ii amd64||missing|\n", "", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("dpkg --force-confdef --force-confold --configure -a\n") >= 0);
			DMibExpectTrue(Log.f_Find(" -f install -y -qq --no-remove\n") >= 0);
			DMibExpect(Log.f_Find("--no-install-recommends"), <, 0);
		}

		{
			DMibTestPath("Recovery Waits For The Lock");

			AuditOutput = "The following packages are only half configured, probably due to problems\nconfiguring them the first time.\n missing\n";
			LockedOutput = "owner\nother\n";
			auto ResetAudit = g_OnScopeExit / [&]
				{
					AuditOutput.f_Clear();
					LockedOutput.f_Clear();
				}
			;

			uint32 ExitCode = 1;
			CStr Log = fRun(fg_CreateVector<CStr>("missing"), "iF amd64||missing|\n", "", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			aint nConfigures = 0;
			for (aint iFind = Log.f_Find("--configure -a\n"); iFind >= 0; iFind = Log.f_Find(iFind + 1, "--configure -a\n"))
				++nConfigures;
			DMibExpect(nConfigures, ==, 3);
			DMibExpect(Log.f_Find(" install -y -qq --no-install-recommends --no-remove missing\n"), >, Log.f_Find("sleep 10"));
		}

		{
			DMibTestPath("Repair Of Unmet Dependencies");

			// The ended run unpacked a package but not the package it depends on, so the configuration fails and apt-get installs the dependency
			AuditOutput = "The following packages are only half configured, probably due to problems\nconfiguring them the first time.\n missing\n";
			UnmetOutput = "1\n";
			auto ResetAudit = g_OnScopeExit / [&]
				{
					AuditOutput.f_Clear();
					UnmetOutput.f_Clear();
				}
			;

			uint32 ExitCode = 1;
			CStr Log = fRun(fg_CreateVector<CStr>("missing"), "iF amd64||missing|\n", "", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			aint iConfigure = Log.f_Find("dpkg --force-confdef --force-confold --configure -a\n");
			DMibExpect(iConfigure, >=, 0);
			aint iFix = Log.f_Find(" -f install -y -qq --no-remove\n");
			DMibExpect(iFix, >, iConfigure);
			DMibExpect(Log.f_Find(" install -y -qq --no-install-recommends --no-remove missing\n"), >, iFix);
		}

		{
			DMibTestPath("Interrupted With A Clean Audit");

			// dpkg recorded the last package of the ended run but didn't empty its update journal, which apt-get refuses to install with
			JournalOutput = "0001\n";
			auto ResetJournal = g_OnScopeExit / [&]
				{
					JournalOutput.f_Clear();
				}
			;

			uint32 ExitCode = 1;
			CStr Log = fRun(fg_CreateVector<CStr>("missing"), "", "", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			aint iConfigure = Log.f_Find("dpkg --force-confdef --force-confold --configure -a\n");
			DMibExpect(iConfigure, >=, 0);
			aint iFix = Log.f_Find(" -f install -y -qq --no-remove\n");
			DMibExpect(iFix, >, iConfigure);
			DMibExpect(Log.f_Find(" install -y -qq --no-install-recommends --no-remove missing\n"), >, iFix);
		}

		{
			DMibTestPath("Temporary Journal File With A Clean Audit");

			// dpkg writes tmp.i while it records a change, so the file alone isn't an interrupted run
			JournalOutput = "tmp.i\n";
			auto ResetJournal = g_OnScopeExit / [&]
				{
					JournalOutput.f_Clear();
				}
			;

			uint32 ExitCode = 1;
			CStr Log = fRun(fg_CreateVector<CStr>("missing"), "ii amd64||missing|\n", "", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpect(Log.f_Find("--configure -a"), <, 0);
			DMibExpect(Log.f_Find("apt-get"), <, 0);
		}

		{
			DMibTestPath("Repair After Updating Stale Indexes");

			// The repair needs a version that the indexes still name but the mirror no longer has, so it runs again after an update
			AuditOutput = "The following packages are only half configured, probably due to problems\nconfiguring them the first time.\n missing\n";
			StaleOutput = "1\n";
			auto ResetAudit = g_OnScopeExit / [&]
				{
					AuditOutput.f_Clear();
					StaleOutput.f_Clear();
				}
			;

			uint32 ExitCode = 1;
			CStr Log = fRun(fg_CreateVector<CStr>("missing"), "iF amd64||missing|\n", "", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			aint iFix = Log.f_Find(" -f install -y -qq --no-remove\n");
			DMibExpect(iFix, >=, 0);
			aint iUpdate = Log.f_Find(" update -qq\n");
			DMibExpect(iUpdate, >, iFix);
			aint iSecondFix = Log.f_Find(iUpdate, " -f install -y -qq --no-remove\n");
			DMibExpect(iSecondFix, >, iUpdate);
			DMibExpect(Log.f_Find(" install -y -qq --no-install-recommends --no-remove missing\n"), >, iSecondFix);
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

	DMibTestSuite("Arch Install Script")
	{
		CStr RootDirectory = CFile::fs_GetProgramDirectory() / "AppManagerArchInstallScript";
		CStr StubDirectory = RootDirectory / "Stubs";

		fg_TestAddCleanupPath(RootDirectory);

		if (CFile::fs_FileExists(RootDirectory))
			CFile::fs_DeleteDirectoryRecursive(RootDirectory);

		CFile::fs_CreateDirectory(StubDirectory);

		// The pacman stub knows the group xorg-apps with the members listed in Members, and the sync packages listed in SyncPackages. Its -T lists
		// the names that aren't in Installed, and its -S adds the packages it is given to Installed, a group as its members. -Syu refreshes the
		// sync databases: the members of the group become those in RefreshedMembers when that file exists. It records each invocation.
		CStr StubPath = StubDirectory / "pacman";
		CStr Stub = "#!/bin/sh\n"
			"echo \"pacman $*\" >> '{0}'\n"
			"fMembers()\n"
			"(\n"
			"	if [ \"$1\" = xorg-apps ]; then\n"
			"		cat '{2}'\n"
			"	else\n"
			"		exit 1\n"
			"	fi\n"
			")\n"
			"case \"$1\" in\n"
			"-Sgq)\n"
			"	fMembers \"$2\"\n"
			"	;;\n"
			"-Si)\n"
			"	grep -Fxq -- \"$2\" '{4}'\n"
			"	;;\n"
			"-T)\n"
			"	shift\n"
			"	Status=0\n"
			"	for Name in \"$@\"; do\n"
			"		if ! grep -Fxq -- \"$Name\" '{1}'; then\n"
			"			echo \"$Name\"\n"
			"			Status=127\n"
			"		fi\n"
			"	done\n"
			"	exit $Status\n"
			"	;;\n"
			"-Syu)\n"
			"	if [ -f '{3}' ]; then\n"
			"		cp '{3}' '{2}'\n"
			"	fi\n"
			"	;;\n"
			"-S)\n"
			"	shift\n"
			"	while case \"$1\" in --*) true;; *) false;; esac; do shift; done\n"
			"	for Name in \"$@\"; do\n"
			"		fMembers \"$Name\" >> '{1}' || echo \"$Name\" >> '{1}'\n"
			"	done\n"
			"	;;\n"
			"esac\n"_f
			<< (RootDirectory / "Log")
			<< (RootDirectory / "Installed")
			<< (RootDirectory / "Members")
			<< (RootDirectory / "RefreshedMembers")
			<< (RootDirectory / "SyncPackages")
		;
		CFile::fs_WriteStringToFile(StubPath, Stub, false);
		CFile::fs_SetAttributes(StubPath, EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute);

		auto fRun = [&]
			(CStr const &_Installed, CStr const &_RefreshedMembers, uint32 &o_ExitCode, CStr const &_Members = "xauth\nxrandr\n", CStr const &_SyncPackages = "jq\nxauth\nxrandr\n") -> CStr
			{
				CFile::fs_WriteStringToFile(RootDirectory / "Installed", _Installed, false);
				CFile::fs_WriteStringToFile(RootDirectory / "SyncPackages", _SyncPackages, false);
				CFile::fs_WriteStringToFile(RootDirectory / "Log", "", false);
				CFile::fs_WriteStringToFile(RootDirectory / "Members", _Members, false);
				if (CFile::fs_FileExists(RootDirectory / "RefreshedMembers"))
					CFile::fs_DeleteFile(RootDirectory / "RefreshedMembers");
				if (!_RefreshedMembers.f_IsEmpty())
					CFile::fs_WriteStringToFile(RootDirectory / "RefreshedMembers", _RefreshedMembers, false);

				TCMap<CStr, TCVector<CStr>> Dependencies;
				Dependencies["arch"] = fg_CreateVector<CStr>("jq", "xorg-apps");

				CStr Error;
				CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "arch"}, Dependencies, Error);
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
			DMibTestPath("Group Installed");

			uint32 ExitCode = 1;
			CStr Log = fRun("jq\nxauth\nxrandr\n", "", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpect(Log.f_Find("pacman -Syu"), <, 0);
		}

		{
			DMibTestPath("Group Missing");

			uint32 ExitCode = 1;
			CStr Log = fRun("jq\nxauth\n", "", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("pacman -Syu --noconfirm\n") >= 0);
			DMibExpectTrue(Log.f_Find("pacman -S --noconfirm --needed xrandr\n") >= 0);
			DMibExpectTrue(CFile::fs_ReadStringFromFile(RootDirectory / "Installed").f_Find("xrandr") >= 0);
		}

		{
			DMibTestPath("Group Gains A Member On Refresh");

			uint32 ExitCode = 1;
			CStr Log = fRun("jq\nxauth\n", "xauth\nxrandr\nxkill\n", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("pacman -Syu --noconfirm\n") >= 0);
			DMibExpectTrue(Log.f_Find("pacman -S --noconfirm --needed xrandr xkill\n") >= 0);
			DMibExpectTrue(CFile::fs_ReadStringFromFile(RootDirectory / "Installed").f_Find("xkill") >= 0);
		}

		{
			DMibTestPath("Member Dropped On Refresh");

			// The cached sync database lists a member that the refresh drops, which pacman would refuse as a target
			uint32 ExitCode = 1;
			CStr Log = fRun("jq\nxauth\nxrandr\n", "xauth\nxrandr\n", ExitCode, "xauth\nxrandr\nxold\n");
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("pacman -Syu --noconfirm\n") >= 0);
			DMibExpect(Log.f_Find("--needed"), <, 0);
		}

		{
			DMibTestPath("Package Named Like A Group");

			// pacman -S resolves a name that a sync package has to the package, so the members of the group of the same name aren't needed
			uint32 ExitCode = 1;
			CStr Log = fRun("jq\nxorg-apps\n", "", ExitCode, "xauth\nxrandr\n", "jq\nxauth\nxrandr\nxorg-apps\n");
			DMibExpect(ExitCode, ==, 0u);
			DMibExpect(Log.f_Find("pacman -Syu"), <, 0);
		}
	};

	DMibTestSuite("Zypper Install Script")
	{
		CStr RootDirectory = CFile::fs_GetProgramDirectory() / "AppManagerZypperInstallScript";
		CStr StubDirectory = RootDirectory / "Stubs";

		fg_TestAddCleanupPath(RootDirectory);

		if (CFile::fs_FileExists(RootDirectory))
			CFile::fs_DeleteDirectoryRecursive(RootDirectory);

		CFile::fs_CreateDirectory(StubDirectory);

		// rpm -q succeeds when Installed exists, and zypper fails when FailInstall exists, as when shutdown ends it. Both record each invocation.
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

		fWriteStub("rpm", "[ -f '{}' ]\n"_f << (RootDirectory / "Installed"));
		fWriteStub("zypper", "! [ -f '{}' ]\n"_f << (RootDirectory / "FailInstall"));

		auto fRun = [&](bool _bInstalled, bool _bFailInstall, uint32 &o_ExitCode) -> CStr
			{
				CFile::fs_WriteStringToFile(RootDirectory / "Log", "", false);

				auto fSetExists = [&](CStr const &_Path, bool _bExists)
					{
						if (_bExists)
							CFile::fs_WriteStringToFile(_Path, "", false);
						else if (CFile::fs_FileExists(_Path))
							CFile::fs_DeleteFile(_Path);
					}
				;
				fSetExists(RootDirectory / "Installed", _bInstalled);
				fSetExists(RootDirectory / "FailInstall", _bFailInstall);

				TCMap<CStr, TCVector<CStr>> Dependencies;
				Dependencies["Linux"] = fg_CreateVector<CStr>("curl", "jq");

				CStr Error;
				CStr Script = fg_AppManager_BuildOSDependencyInstallScript({.m_ID = "opensuse-leap", .m_Like = {"suse", "opensuse"}}, Dependencies, Error);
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
			CStr Log = fRun(true, false, ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpect(Log.f_Find("zypper"), <, 0);
		}

		{
			DMibTestPath("Install Ended");

			uint32 ExitCode = 0;
			CStr Log = fRun(false, true, ExitCode);
			DMibExpect(ExitCode, !=, 0u);
			DMibExpectTrue(Log.f_Find("zypper --non-interactive install curl jq\n") >= 0);
		}

		{
			DMibTestPath("Install After The Ended One");

			// The next install runs the install again for the packages that are still missing
			uint32 ExitCode = 1;
			CStr Log = fRun(false, false, ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("zypper --non-interactive install curl jq\n") >= 0);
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

		// The brew stub records each invocation with the Homebrew settings it got. Its list fails for formulae named in Missing, and lists the
		// formulae named in Empty with a space and no version, as Homebrew does for a formula directory that an interrupted install left empty.
		CStr StubPath = StubDirectory / "brew";
		CStr Stub = "#!/bin/sh\n"
			"echo \"brew $* AutoUpdate=$HOMEBREW_NO_AUTO_UPDATE InstallUpgrade=$HOMEBREW_NO_INSTALL_UPGRADE ForceApiUpdate=$HOMEBREW_FORCE_API_AUTO_UPDATE\" >> '{}'\n"
			"if [ \"$1\" = list ]; then\n"
			"	shift 2\n"
			"	for Formula in \"$@\"; do\n"
			"		if grep -Fxq -- \"$Formula\" '{}'; then\n"
			"			exit 1\n"
			"		fi\n"
			"	done\n"
			"	for Formula in \"$@\"; do\n"
			"		if grep -Fxq -- \"$Formula\" '{}'; then\n"
			"			echo \"$Formula \"\n"
			"		else\n"
			"			echo \"$Formula 1.0\"\n"
			"		fi\n"
			"	done\n"
			"fi\n"_f
			<< (RootDirectory / "Log")
			<< (RootDirectory / "Missing")
			<< (RootDirectory / "Empty")
		;
		CFile::fs_WriteStringToFile(StubPath, Stub, false);
		CFile::fs_SetAttributes(StubPath, EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute);

		auto fRun = [&](CStr const &_Missing, uint32 &o_ExitCode, CStr const &_Empty = {}) -> CStr
			{
				CFile::fs_WriteStringToFile(RootDirectory / "Missing", _Missing, false);
				CFile::fs_WriteStringToFile(RootDirectory / "Empty", _Empty, false);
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
			DMibExpectTrue(Log.f_Find("brew list --versions jq openssl@3 AutoUpdate=1 InstallUpgrade=1 ForceApiUpdate=\n") >= 0);
			DMibExpect(Log.f_Find("brew install"), <, 0);
		}

		{
			DMibTestPath("Missing");

			uint32 ExitCode = 1;
			CStr Log = fRun("openssl@3\n", ExitCode);
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("brew install jq openssl@3 AutoUpdate=1 InstallUpgrade=1 ForceApiUpdate=1\n") >= 0);
		}

		{
			DMibTestPath("Formula Directory Without A Version");

			uint32 ExitCode = 1;
			CStr Log = fRun("", ExitCode, "openssl@3\n");
			DMibExpect(ExitCode, ==, 0u);
			DMibExpectTrue(Log.f_Find("brew install jq openssl@3 AutoUpdate=1 InstallUpgrade=1 ForceApiUpdate=1\n") >= 0);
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
