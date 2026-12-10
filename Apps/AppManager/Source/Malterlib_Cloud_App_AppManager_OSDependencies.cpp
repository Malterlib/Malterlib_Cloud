// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	namespace
	{
		using namespace NMib::NStr;
		using namespace NMib::NContainer;

		CStr fg_UnquoteOSReleaseValue(CStr const &_Value)
		{
			CStr Value = _Value.f_Trim();
			if (Value.f_GetLen() >= 2 && (Value.f_StartsWith("\"") || Value.f_StartsWith("'")) && Value.f_Right(1) == Value.f_Left(1))
				Value = Value.f_Extract(1).f_Left(Value.f_GetLen() - 2);

			return Value;
		}

		bool fg_IsValidPackageName(CStr const &_Package)
		{
			// A leading hyphen can turn a package name into an option. A trailing hyphen tells apt-get install to remove it.
			if (_Package.f_IsEmpty() || _Package.f_StartsWith("/") || _Package.f_StartsWith("-") || _Package.f_EndsWith("-"))
				return false;

			for (auto Char : _Package)
			{
				if (Char >= 'a' && Char <= 'z')
					continue;
				if (Char >= 'A' && Char <= 'Z')
					continue;
				if (Char >= '0' && Char <= '9')
					continue;
				if (Char == '@' || Char == '.' || Char == '_' || Char == '+' || Char == '-' || Char == ':')
					continue;

				// A qualified Homebrew formula includes its tap.
				if (Char == '/')
					continue;

				return false;
			}

			return true;
		}
	}

	CAppManagerOSIdentity fg_AppManager_ParseOSRelease(NStr::CStr const &_Contents)
	{
		using namespace NMib::NStr;

		CAppManagerOSIdentity Identity;

		for (auto &Line : _Contents.f_Split("\n"))
		{
			auto iEquals = Line.f_Find("=");
			if (iEquals < 0)
				continue;

			CStr Key = Line.f_Left(iEquals).f_Trim();
			CStr Value = fg_UnquoteOSReleaseValue(Line.f_Extract(iEquals + 1));

			if (Key == "ID")
				Identity.m_ID = Value.f_LowerCase();
			else if (Key == "ID_LIKE")
			{
				for (auto &Like : Value.f_Split(" "))
				{
					if (!Like.f_IsEmpty())
						Identity.m_Like.f_Insert(Like.f_LowerCase());
				}
			}
		}

		return Identity;
	}

	CAppManagerOSIdentity fg_AppManager_GetOSIdentity()
	{
		using namespace NMib::NStr;

#if defined(DPlatformFamily_macOS)
		return {.m_ID = "macos"};
#elif defined(DPlatformFamily_Windows)
		return {.m_ID = "windows"};
#else
		CStr Contents;

		// os-release specifies /usr/lib/os-release as the fallback when /etc/os-release is missing.
		for (auto *pPath : {"/etc/os-release", "/usr/lib/os-release"})
		{
			try
			{
				Contents = NFile::CFile::fs_ReadStringFromFile(CStr(pPath));
				break;
			}
			catch (NException::CException const &)
			{
			}
		}

		auto Identity = fg_AppManager_ParseOSRelease(Contents);
		if (Identity.m_ID.f_IsEmpty())
			Identity.m_ID = "linux";

		return Identity;
#endif
	}

	// Returns an empty script when no selector matches. Sets o_Error when a matching dependency cannot be installed.
	auto fg_AppManager_BuildOSDependencyInstallScript
		(
			CAppManagerOSIdentity const &_Identity
			, NContainer::TCMap<NStr::CStr, NContainer::TCVector<NStr::CStr>> const &_Dependencies
			, NStr::CStr &o_Error
		)
		-> NStr::CStr
	{
		using namespace NMib::NStr;
		using namespace NMib::NContainer;

		o_Error = {};

		bool bLinux = _Identity.m_ID != "macos" && _Identity.m_ID != "windows";

		auto fMatchesIdentity = [&](CStr const &_Selector)
			{
				CStr Selector = _Selector.f_LowerCase();
				if (Selector == "*")
					return true;

				if (Selector == _Identity.m_ID)
					return true;

				if (bLinux && Selector == "linux")
					return true;

				for (auto &Like : _Identity.m_Like)
				{
					if (Selector == Like)
						return true;
				}

				return false;
			}
		;

		TCSet<CStr> Packages;
		for (auto &SelectorPackages : _Dependencies)
		{
			if (!fMatchesIdentity(_Dependencies.fs_GetKey(SelectorPackages)))
				continue;

			for (auto &Package : SelectorPackages)
				Packages[Package];
		}

		if (Packages.f_IsEmpty())
			return {};

		CStr PackageList;
		for (auto &Package : Packages)
		{
			if (!fg_IsValidPackageName(Package))
			{
				o_Error = fg_Format("'{}' is not a valid package name", Package);
				return {};
			}

			if (!PackageList.f_IsEmpty())
				PackageList += " ";
			PackageList += Package;
		}

		auto fUsesManager = [&](CStr const &_ID)
			{
				if (_Identity.m_ID == _ID)
					return true;

				for (auto &Like : _Identity.m_Like)
				{
					if (Like == _ID)
						return true;
				}

				return false;
			}
		;

		// Check for installed packages first. Linux package managers can write their databases even when every requirement is already met, which
		// fails on read-only roots.
		if (fUsesManager("debian") || fUsesManager("ubuntu"))
		{
			// apt fails immediately on a held lock by default. Its lock timeout does not cover the apt-get update list lock, so retry that lock
			// separately. Mark installed packages and providers of virtual names as manual so autoremove keeps them. A failed mark only warns.
			// Automatic patching in the same AppManager, which runs autoremove, waits for these installations, so only another apt run, like an
			// administrator's or the host's patching while a Local agent installs, can remove a package between the query and the mark.
			// Use the second status character to identify installed packages. A qualified package name matches its installed architecture, with
			// all packages also matching the native architecture. A bare name, real or virtual, matches native, all or Multi-Arch: foreign
			// packages, as a bare dependency does. A virtual name can also be qualified with the provider's architecture, using the native
			// architecture for all providers. Check missing names and architectures explicitly because apt-get can interpret an unknown name as a
			// pattern. Declarations qualify a name only with a concrete architecture that the package exists for, not with an alias like native.
			// A bare name means the package of the native architecture, or one that is Multi-Arch: foreign: a package that exists only for another
			// architecture is declared with that architecture.
			// AppManager shutdown ends an installation with its process tree, which can leave dpkg interrupted, and apt-get refuses to install until
			// dpkg --configure -a has run. When dpkg --audit reports anything, the script runs the repair of the package managers before it reads
			// the installed packages: dpkg --configure -a and then apt-get -f install, both keeping locally edited configuration files, since nothing
			// answers a prompt. apt-get -f install also runs when the configuration fails, as for a package whose dependency the ended run hadn't
			// unpacked yet, which apt-get installs. Another dpkg run, like an unattended upgrade, can hold the lock, so the configuration waits for
			// it as apt-get does, and dpkg runs in the C locale so that its lock message, which names the owner of the lock or another process, can
			// be recognized. dpkg can also be interrupted after it recorded the last package but before it emptied its update journal, which
			// dpkg --audit doesn't report but apt-get refuses, so a journal with entries also leads to the repair. When apt-get -f install fails, as
			// on indexes that name versions the mirror no longer has, the indexes are updated and the repair runs once more. The repair is the one of
			// apt and dpkg alone: a state that they don't repair, as a package that dpkg left half-installed in an unpack, is left to the
			// administrator.
			return fg_Format
				(
					"set -e\n"
					"export DEBIAN_FRONTEND=noninteractive\n"
					"export NEEDRESTART_MODE=l\n"
					"UpdateIndexes() (\n"
					"	Attempt=0\n"
					"	while ! Output=\"$(apt-get -o DPkg::Lock::Timeout=600 update -qq 2>&1)\"; do\n"
					"		Attempt=$((Attempt + 1))\n"
					"		case \"$Output\" in\n"
					"			*/var/lib/apt/lists/lock*) ;;\n"
					"			*) printf '%s\\n' \"$Output\" >&2; exit 1;;\n"
					"		esac\n"
					"		if [ $Attempt -ge 60 ]; then\n"
					"			printf '%s\\n' \"$Output\" >&2\n"
					"			exit 1\n"
					"		fi\n"
					"		sleep 10\n"
					"	done\n"
					")\n"
					"Attempt=0\n"
					"Repair=\n"
					"while [ -n \"$(dpkg --audit 2>&1)\" ] || ls -A /var/lib/dpkg/updates 2>/dev/null | grep -qx '[0-9][0-9]*'; do\n"
					"	Repair=1\n"
					"	if Output=\"$(LC_ALL=C dpkg --force-confdef --force-confold --configure -a </dev/null 2>&1)\"; then\n"
					"		printf '%s\\n' \"$Output\"\n"
					"		break\n"
					"	fi\n"
					"	case \"$Output\" in\n"
					"		*\"locked by \"*) ;;\n"
					"		*) printf '%s\\n' \"$Output\"; break;;\n"
					"	esac\n"
					"	Attempt=$((Attempt + 1))\n"
					"	if [ $Attempt -ge 60 ]; then\n"
					"		printf '%s\\n' \"$Output\" >&2\n"
					"		exit 1\n"
					"	fi\n"
					"	sleep 10\n"
					"done\n"
					"Fix=\"apt-get -o DPkg::Lock::Timeout=600 -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold -f install -y -qq --no-remove\"\n"
					"if [ -n \"$Repair\" ] && ! $Fix </dev/null; then\n"
					"	UpdateIndexes\n"
					"	$Fix </dev/null\n"
					"fi\n"
					"Installed=\"$(dpkg-query -W -f='{}' | grep '^.i ' | cut -c4- | awk -v Native=\"$(dpkg --print-architecture)\" '{}')\"\n"
					"Missing=\n"
					"Satisfying=\n"
					"for Package in {}; do\n"
					"	Providers=\"$(printf '%s\\n' \"$Installed\" | awk -v Name=\"$Package\" '{}')\"\n"
					"	if [ -z \"$Providers\" ]; then\n"
					"		Missing=\"$Missing $Package\"\n"
					"	else\n"
					"		Satisfying=\"$Satisfying $Providers\"\n"
					"	fi\n"
					"done\n"
					"Automatic=\n"
					"if [ -n \"$Satisfying\" ]; then\n"
					"	Automatic=\"$(apt-mark showauto $Satisfying 2>/dev/null || true)\"\n"
					"fi\n"
					"if [ -n \"$Automatic\" ] && ! apt-mark manual $Automatic >/dev/null; then\n"
					"	echo \"Failed to mark $Automatic as installed manually, so apt-get autoremove can remove them\" >&2\n"
					"fi\n"
					"if [ -z \"$Missing\" ]; then\n"
					"	exit 0\n"
					"fi\n"
					"UpdateIndexes\n"
					"Architectures=\"$(dpkg --print-architecture; dpkg --print-foreign-architectures)\"\n"
					"for Package in $Missing; do\n"
					"	Name=\"$(printf '%s\\n' \"$Package\" | cut -d: -f1)\"\n"
					"	Architecture=\"$(printf '%s\\n' \"$Package\" | cut -s -d: -f2-)\"\n"
					"	if [ \"$Name\" != \"$Package\" ] && ! printf '%s\\n' all $Architectures | grep -Fxq -- \"$Architecture\"; then\n"
					"		echo \"dpkg has no architecture named $Architecture for $Name\" >&2\n"
					"		exit 1\n"
					"	fi\n"
					"	if ! apt-cache --all-names pkgnames \"$Name\" | grep -Fxq -- \"$Name\"; then\n"
					"		echo \"No package or virtual package is named $Name\" >&2\n"
					"		exit 1\n"
					"	fi\n"
					"done\n"
					// Keep locally edited dpkg configuration files because a noninteractive frontend cannot answer the replacement prompt.
					"apt-get -o DPkg::Lock::Timeout=600 -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold install -y -qq --no-install-recommends "
					"--no-remove $Missing\n"
					, "${db:Status-Abbrev}${Architecture}|${Multi-Arch}|${Package}|${Provides}\\n"
					, "BEGIN { FS = \"|\" } {"
					" Package = ($1 == Native || $1 == \"all\") ? $3 : ($3 \":\" $1);"
					" print $3 \":\" $1 \" \" Package;"
					" if ($1 == \"all\") print $3 \":\" Native \" \" Package;"
					" Bare = ($1 == Native || $1 == \"all\" || $2 == \"foreign\");"
					" if (Bare) print $3 \" \" Package;"
					" Count = split($4, Provides, \",\");"
					" for (i = 1; i <= Count; ++i) {"
					" Name = Provides[i]; sub(/\\(.*/, \"\", Name); gsub(/ /, \"\", Name);"
					" if (Name != \"\") { if (Bare) print Name \" \" Package; print Name \":\" ($1 == \"all\" ? Native : $1) \" \" Package }"
					" }"
					" }"
					, PackageList
					, "$1 == Name { print $2 }"
				)
			;
		}

		// These package managers have no repair to run after shutdown ended an install: the next install installs the packages that are still
		// missing, and a package recorded as installed before its install script finished is left as it is.
		auto fInstall = [&](CStr const &_InstalledCheck, CStr const &_Install) -> CStr
			{
				return CStr("set -e\n")
					+ "if "
					+ _InstalledCheck
					+ " >/dev/null 2>&1; then\n"
					"	exit 0\n"
					"fi\n"
					+ _Install
				;
			}
		;

		// Minimal images can provide microdnf in place of dnf.
		if (fUsesManager("fedora") || fUsesManager("rhel") || fUsesManager("centos"))
		{
			return fInstall
				(
					"rpm -q " + PackageList
					, "Dnf=dnf\n"
					"if ! command -v dnf >/dev/null 2>&1; then\n"
					"	Dnf=microdnf\n"
					"fi\n"
					"\"$Dnf\" install -y "
					+ PackageList
					+ "\n"
				)
			;
		}

		// Alpine images can omit repository indexes. --no-cache fetches them without persisting them. As with the other package managers, a
		// package that is present counts as installed, also when another package pulled it in; the administrator of the guest doesn't remove
		// packages that the declared dependencies of its applications need.
		if (fUsesManager("alpine"))
			return fInstall("apk info -e " + PackageList, "apk add --no-cache " + PackageList + "\n");

		if (fUsesManager("arch"))
		{
			// Arch does not support refreshing package databases without upgrading the system. pacman -T also accepts a dependency that an installed
			// package provides, like java-runtime, and lists the unsatisfied ones with exit code 127. Install only those: the sync databases don't
			// have locally built packages, and a provided name would install a second provider. Arch images have pacman, which the identity selects,
			// so exit code 127 is its report of unsatisfied dependencies. The system upgrade refreshes the sync databases, which can give a group new
			// members or drop ones that cached databases list, and can replace installed packages with ones that don't provide them, so it runs
			// without targets, what is missing after it is installed in a second step, and then the dependencies are checked again. The local database
			// pacman -T checks doesn't record the repository a package came from, so a dependency names the package without its repository. pacman -T
			// doesn't know package groups, which pacman -S installs, so a group is checked as its members in the sync databases. As pacman -S resolves
			// its targets, a name that a sync package has names that package, also when a group has the name too. Before the first sync an image can
			// lack those databases, and then the group counts as missing and is installed. A declaration that was satisfied stays satisfied until
			// the AppManager restarts, also when a later refresh gives its group new members: an application that needs a member declares it. A
			// declared name that the refreshed databases don't have fails the install after the system upgrade, which every install runs: a check
			// before it would read the cached databases, which can lack new packages. Group members are checked with pacman -T too, so a package
			// that provides the name of a member counts as it: administrators don't replace members of declared groups with other providers. A
			// declared package is a dependency like the others, so an installed provider satisfies it, as nodejs-lts-jod does nodejs: installing the
			// package would conflict with the provider, and an administrator who installs a provider in place of a package chooses it for the
			// applications that declare the package.
			for (auto &Package : Packages)
			{
				if (Package.f_Find("/") >= 0)
				{
					o_Error = fg_Format("Arch package '{}' names a repository: declare the package name without it", Package);
					return {};
				}
			}

			// pacman has no repair to run after shutdown ended an install: the next install installs the targets that are still missing, and a
			// package recorded as installed before its install script finished is left as it is. The ended pacman leaves the lock of the database,
			// and pacman then refuses to run, naming the lock, until an administrator removes it: a lock that no running pacman holds can be the
			// one that another pacman just took.
			return fg_Format
				(
					"set -e\n"
					"fTargets()\n"
					"(\n"
					"	for Name in \"$@\"; do\n"
					"		if ! pacman -Si \"$Name\" >/dev/null 2>&1 && Members=\"$(pacman -Sgq \"$Name\" 2>/dev/null)\" && [ -n \"$Members\" ]; then\n"
					"			printf '%s\\n' \"$Members\"\n"
					"		else\n"
					"			printf '%s\\n' \"$Name\"\n"
					"		fi\n"
					"	done\n"
					")\n"
					"Missing=\"$(pacman -T $(fTargets {}) || [ $? -eq 127 ])\"\n"
					"if [ -z \"$Missing\" ]; then\n"
					"	exit 0\n"
					"fi\n"
					"pacman -Syu --noconfirm\n"
					"Missing=\"$(pacman -T $(fTargets {}) || [ $? -eq 127 ])\"\n"
					"if [ -n \"$Missing\" ]; then\n"
					"	pacman -S --noconfirm --needed $Missing\n"
					"fi\n"
					"if ! Missing=\"$(pacman -T $(fTargets {}))\"; then\n"
					"	echo \"Dependencies that the installed packages don't provide: $Missing\" >&2\n"
					"	exit 1\n"
					"fi\n"
					, PackageList
					, PackageList
					, PackageList
				)
			;
		}

		if (fUsesManager("suse") || fUsesManager("opensuse") || fUsesManager("opensuse-leap") || fUsesManager("opensuse-tumbleweed") || fUsesManager("sles"))
		{
			// zypper also updates the listed packages that are already installed, to versions that patching would install too.
			return fInstall("rpm -q " + PackageList, "zypper --non-interactive install " + PackageList + "\n");
		}

		if (_Identity.m_ID == "macos")
		{
			// Homebrew refuses root. A root AppManager runs it as the owner of the brew executable. Check for installed formulae first, as on
			// Linux, and keep Homebrew from updating itself or upgrading the declared formulae that are installed, which other applications and the
			// administrator use. Installing a missing formula can still upgrade the installed formulae it depends on, and Homebrew then upgrades or
			// reinstalls their dependents, as for any brew install. The check matches formulae by name: the administrator doesn't install a formula
			// of the same name from another tap. A formula counts as installed when it lists a version: an interrupted install can leave its
			// directory without one, which Homebrew lists as the name and a space. An install refreshes the formula metadata, which can predate a
			// formula that an application needs. Third-party taps are Git checkouts that only brew update refreshes, which also updates Homebrew,
			// so a formula added to a tap since the administrator last updated it fails to install until the administrator runs brew update.
			// Formulae that are present count as installed, also one that another formula installed as its dependency and an install that brew was
			// stopped in: administrators don't remove declared formulae and finish installs they interrupt. A present formula isn't marked as
			// installed on request, so once no formula depends on it brew autoremove, or the cleanup that a later brew install runs, can remove it;
			// administrators keep declared formulae installed, and the next AppManager start installs a removed one again. When one is missing,
			// every declared formula is passed to brew install, which skips the installed ones; a declared formula that the administrator unlinked
			// or keeps at an older version can then be linked or upgraded, so administrators don't unlink or hold back declared formulae.
			// Declared formulae have a stable version: brew install without --HEAD can't install a HEAD-only formula, so applications don't
			// declare one.
			return fg_Format
				(
					"set -e\n"
					"BrewExecutable=\"$(command -v brew || true)\"\n"
					"if [ -z \"$BrewExecutable\" ]; then\n"
					"	for Candidate in /opt/homebrew/bin/brew /usr/local/bin/brew; do\n"
					"		if [ -x \"$Candidate\" ]; then\n"
					"			BrewExecutable=\"$Candidate\"\n"
					"			break\n"
					"		fi\n"
					"	done\n"
					"fi\n"
					"if [ -z \"$BrewExecutable\" ]; then\n"
					"	echo \"Homebrew is not installed\" >&2\n"
					"	exit 1\n"
					"fi\n"
					"if [ \"$(id -u)\" = \"0\" ]; then\n"
					"	BrewUser=\"$(stat -L -f %Su \"$BrewExecutable\")\"\n"
					"	set -- sudo -u \"$BrewUser\" -H env HOMEBREW_NO_AUTO_UPDATE=1 HOMEBREW_NO_INSTALL_UPGRADE=1\n"
					"else\n"
					"	set -- env HOMEBREW_NO_AUTO_UPDATE=1 HOMEBREW_NO_INSTALL_UPGRADE=1\n"
					"fi\n"
					"if Listed=\"$(\"$@\" \"$BrewExecutable\" list --versions {} 2>/dev/null)\" && ! printf '%s\\n' \"$Listed\" | grep -qvE '^[^ ]+ +[^ ]'; then\n"
					"	exit 0\n"
					"fi\n"
					"\"$@\" HOMEBREW_FORCE_API_AUTO_UPDATE=1 \"$BrewExecutable\" install {}\n"
					, PackageList
					, PackageList
				)
			;
		}

		o_Error = fg_Format("No supported package manager for operating system '{}'", _Identity.m_ID);
		return {};
	}
}

namespace NMib::NCloud::NAppManager
{
	CStr CAppManagerActor::fsp_GetOSDependenciesFingerprint(TCMap<CStr, TCVector<CStr>> const &_Dependencies)
	{
		// Length-prefix names before validation so different lists cannot produce the same fingerprint input.
		CStr Fingerprint;
		for (auto &Packages : _Dependencies)
		{
			auto &Selector = _Dependencies.fs_GetKey(Packages);
			Fingerprint += "{}:{}:"_f << Selector.f_GetLen() << Selector;
			for (auto &Package : Packages)
				Fingerprint += " {}:{}"_f << Package.f_GetLen() << Package;
			Fingerprint += "\n";
		}

		return Fingerprint;
	}

	TCFuture<void> CAppManagerActor::fp_InstallOSDependencies(TCMap<CStr, TCVector<CStr>> _Dependencies)
	{
		auto SequenceSubscription = co_await mp_OSDependenciesSequencer.f_Sequence();

		// The same dependency set may finish installing while this request waits for the package manager.
		CStr Fingerprint = fsp_GetOSDependenciesFingerprint(_Dependencies);
		if (mp_InstalledOSDependenciesFingerprints.f_FindEqual(Fingerprint))
			co_return {};

		CAppManagerOSIdentity Identity;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			Identity = co_await
				(
					g_Dispatch(BlockingActorCheckout) / []()
					{
						return fg_AppManager_GetOSIdentity();
					}
				)
			;
		}

		CStr Error;
		CStr Script = fg_AppManager_BuildOSDependencyInstallScript(Identity, _Dependencies, Error);
		if (!Error.f_IsEmpty())
			co_return DMibErrorInstance(fg_Move(Error));

		// No selector matches this OS. Remember it so later launches don't wait for the package manager again.
		if (Script.f_IsEmpty())
		{
			mp_InstalledOSDependenciesFingerprints[Fingerprint];
			co_return {};
		}

		// Wait for host admission before starting an installation that could be interrupted by a stop or reboot and leave packages broken.
		if (mp_bEnvironmentAgent && !mp_EnvironmentHostActor)
			co_return DMibErrorInstance("Not connected to the environment host, which admits the installation");

		++mp_nEnvironmentOSDependencyInstalls;
		auto ReportFinished = g_OnScopeExit / [this]
			{
				--mp_nEnvironmentOSDependencyInstalls;
				if (mp_bEnvironmentAgent)
					fp_ReportEnvironmentBusyToHost() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to report the environment update state");
			}
		;

		// Send the completion report even if the start report failed. A timeout does not establish that the host never received it.
		if (mp_bEnvironmentAgent)
		{
			auto ReportResult = co_await fp_ReportEnvironmentBusyToHost().f_Wrap();
			if (!ReportResult)
				co_return DMibErrorInstance("The environment host did not admit the installation: {}"_f << ReportResult.f_GetExceptionStr());
		}

		CProcessLaunchParams LaunchParams = CProcessLaunchParams::fs_LaunchExecutable("/bin/sh", fg_CreateVector<CStr>("-ec", Script), mp_State.m_RootDirectory, {});
		LaunchParams.m_bMergeEnvironment = true;

		// Shutdown ends the installation with the package manager. The install script of the next launch runs the repair of apt, and installs
		// the packages that are still missing.
		auto Result = co_await fp_LaunchSimpleEndedAtShutdown(CProcessLaunchActor::CSimpleLaunch(LaunchParams, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode))
			.f_Wrap()
		;

		if (!Result)
			co_return Result.f_GetException();

		if (CStr Errors = Result->f_GetStdErr().f_Trim(); !Errors.f_IsEmpty())
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "The OS dependency installation reported: {}", Errors);

		mp_InstalledOSDependenciesFingerprints[Fingerprint];

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_EnsureOSDependencies(TCSharedPointer<CApplication> _pApplication)
	{
		auto &Dependencies = _pApplication->m_Settings.m_OSDependencies;
		if (Dependencies.f_IsEmpty())
			co_return {};

		CStr Fingerprint = fsp_GetOSDependenciesFingerprint(Dependencies);

		// The installation cache outlives ephemeral application entries. Recreating the container starts a new agent with an empty cache and a
		// fresh OS.
		if (mp_InstalledOSDependenciesFingerprints.f_FindEqual(Fingerprint))
			co_return {};

		fp_SetAppLaunchStatus(_pApplication, "Installing OS dependencies", CAppManagerInterface::EStatusSeverity_Warning);

		auto Result = co_await fp_InstallOSDependencies(fg_TempCopy(Dependencies)).f_Wrap();
		if (!Result)
			co_return DMibErrorInstance("Failed to install OS dependencies for '{}': {}"_f << _pApplication->m_Name << Result.f_GetExceptionStr());

		co_return {};
	}

	// Shutdown ends within 90 seconds, so it terminates the process trees of these launches instead of waiting for them, and refuses the ones that
	// start after it began. The tree is terminated only at shutdown: a launch that ends by itself keeps the processes it left running, like
	// services that a package starts.
	auto CAppManagerActor::fp_LaunchSimpleEndedAtShutdown(CProcessLaunchActor::CSimpleLaunch _Launch) -> TCFuture<CProcessLaunchActor::CSimpleLaunchResult>
	{
		// The distributed app sets its flag before it prepares the distribution manager for shutdown, which can suspend before fp_StopApp sets
		// mp_bStoppingApp. A destroy without a shutdown ends the launches too.
		if (mp_State.m_bStoppingApp || mp_bStoppingApp || mp_bLaunchesEndedAtShutdown)
			co_return DMibErrorInstance("The AppManager is shutting down");

		// The process group also holds the descendants whose parents have exited.
		_Launch.m_Params.m_bCreateNewProcessGroup = true;

		TCActor<CProcessLaunchActor> LaunchActor = fg_ConstructActor<CProcessLaunchActor>();

		uint64 iLaunch = ++mp_iLaunchEndedAtShutdown;
		mp_LaunchesEndedAtShutdown[iLaunch] = LaunchActor;
		auto RemoveLaunch = g_OnScopeExit / [this, iLaunch]
			{
				mp_LaunchesEndedAtShutdown.f_Remove(iLaunch);
			}
		;

		auto Result = co_await LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(_Launch)).f_Wrap();

		co_await fg_Move(LaunchActor).f_Destroy().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy the process launch");

		if (!Result)
			co_return Result.f_GetException();

		co_return fg_Move(*Result);
	}

	// Package installs and image pulls end with their process trees, and later ones are refused. Shutdown ends them as it starts, and a destroy
	// without a shutdown as it starts.
	void CAppManagerActor::fp_EndLaunchesAtShutdown()
	{
		mp_bLaunchesEndedAtShutdown = true;

		for (auto &LaunchActor : mp_LaunchesEndedAtShutdown)
			fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_TerminateProcessTree) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end a process launch at shutdown");
	}

	// The short commands that still run end with their process trees. A command keeps its own timeout, which can end after the force-stop
	// deadline, like a container stop that began before the shutdown, so the shutdown, and a destroy, call this once their force-stops ended.
	void CAppManagerActor::fp_EndShortCommands()
	{
		for (auto &LaunchActor : mp_ShortCommandLaunches)
			fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_TerminateProcessTree) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end a command at shutdown");
	}

	// Runs a command that ends by itself within seconds, like a container stop or inspection, which stops and shutdown wait for. A command that
	// runs longer than _Timeout, as a container runtime that doesn't answer, ends with its process tree, as does one that still runs when the
	// force-stops of the shutdown ended.
	auto CAppManagerActor::fp_LaunchShortCommand(CProcessLaunchActor::CSimpleLaunch _Launch, fp64 _Timeout) -> TCFuture<CProcessLaunchActor::CSimpleLaunchResult>
	{
		_Launch.m_Params.m_bCreateNewProcessGroup = true;

		if (mp_ShutdownStopwatch.f_IsValid())
			_Timeout = fg_Min(_Timeout, fp_ShutdownForceStopTimeLeft());

		TCActor<CProcessLaunchActor> LaunchActor = fg_ConstructActor<CProcessLaunchActor>();

		uint64 iLaunch = ++mp_iShortCommandLaunch;
		mp_ShortCommandLaunches[iLaunch] = LaunchActor;
		auto RemoveLaunch = g_OnScopeExit / [this, iLaunch]
			{
				mp_ShortCommandLaunches.f_Remove(iLaunch);
			}
		;

		CStr Command = _Launch.m_LogName;
		auto Result = co_await LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(_Launch))
			.f_Timeout(_Timeout, "Timed out after {} seconds running '{}'"_f << _Timeout << Command)
			.f_Wrap()
		;

		if (!Result)
			co_await fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_TerminateProcessTree).f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end a command that timed out");

		co_await fg_Move(LaunchActor).f_Destroy().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy the process launch");

		if (!Result)
			co_return Result.f_GetException();

		co_return fg_Move(*Result);
	}
}
