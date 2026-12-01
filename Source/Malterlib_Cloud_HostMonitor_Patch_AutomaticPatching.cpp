// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_HostMonitor.h"
#include "Malterlib_Cloud_HostMonitor_Internal.h"

#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Process/ProcessLaunchActor>

namespace NMib::NCloud
{
	using namespace NProcess;

	// The package manager runs in a process group of its own, so that the end of the patching terminates the processes it starts with it, like
	// dpkg and its maintainer scripts. Returns the standard output.
	TCFuture<CStr> CHostMonitor::CInternal::f_RunApt(CStr _Application, TCVector<CStr> _Params)
	{
		if (m_bPatchingEnded)
			co_return DMibErrorInstance("The patching of the host monitor has ended");

		TCActor<CProcessLaunchActor> LaunchActor(fg_Construct());
		auto AutoDestroy = co_await fg_AsyncDestroy(LaunchActor);

		uint64 iLaunch = ++m_iPackageManagerLaunch;
		m_PackageManagerLaunches[iLaunch] = LaunchActor;
		auto RemoveLaunch = g_OnScopeExit / [this, iLaunch]
			{
				m_PackageManagerLaunches.f_Remove(iLaunch);
			}
		;

		CProcessLaunchActor::CSimpleLaunch Launch
			{
				_Application
				, _Params
				, CFile::fs_GetProgramDirectory()
				, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
			}
		;

		Launch.m_ToLog = CProcessLaunchActor::ELogFlag_Error | CProcessLaunchActor::ELogFlag_StdOut | CProcessLaunchActor::ELogFlag_StdErr;
		Launch.m_Params.m_Environment["DEBIAN_FRONTEND"] = "noninteractive";
		Launch.m_Params.m_Environment["NEEDRESTART_MODE"] = "l";
		Launch.m_Params.m_bCreateNewProcessGroup = true;

		auto Result = co_await LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(Launch));

		co_return Result.f_GetStdOut();
	}

	// The end of the patching, or of an OS dependency installation, can stop dpkg after it unpacked the last pending upgrade, and apt-check,
	// which compares versions, then reports no upgrades, so the repair also runs by itself. dpkg --audit lists what an interrupted dpkg left,
	// and the numbered entries of its update journal what it recorded without applying, which apt-get refuses to install with while the audit
	// is clean. dpkg writes tmp.i there during ordinary changes.
	TCFuture<bool> CHostMonitor::CInternal::f_Patch_DpkgRecoveryNeeded()
	{
#ifndef DPlatformFamily_Linux
		co_return false;
#else
		TCActor<CProcessLaunchActor> LaunchActor(fg_Construct());
		auto AutoDestroy = co_await fg_AsyncDestroy(LaunchActor);

		CProcessLaunchActor::CSimpleLaunch Launch
			{
				"/bin/sh"
				,
				{
					"-c"
					, "if command -v dpkg >/dev/null 2>&1; then\n"
					"	dpkg --audit 2>/dev/null || true\n"
					"	ls -A /var/lib/dpkg/updates 2>/dev/null | grep -x '[0-9][0-9]*' || true\n"
					"fi\n"
				}
				, CFile::fs_GetProgramDirectory()
				, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
			}
		;
		Launch.m_ToLog = CProcessLaunchActor::ELogFlag_Error;

		auto Result = co_await LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(Launch)).f_Wrap();
		if (!Result)
		{
			DMibLogWithCategory(Malterlib/Cloud/HostMonitor, Warning, "Failed to check for an interrupted dpkg run: {}", Result.f_GetExceptionStr());
			co_return false;
		}

		co_return !Result->f_GetStdOut().f_Trim().f_IsEmpty();
#endif
	}

	// A patching that the cleanup of the monitor ended in dpkg leaves packages for dpkg --configure -a to finish, which apt-get refuses to run
	// before. The repair is the one of the package managers: dpkg --configure -a and apt-get -f install, both keeping the configuration files
	// that were changed locally. It runs when dpkg --audit lists anything or the update journal of dpkg has entries, checked again under the
	// package manager turn, as an OS dependency installation can have been running when the patch status was read. Another dpkg run, like an
	// administrator's, can hold the lock, so the configuration waits for it as the OS dependency installations of AppManager do, with dpkg in
	// the C locale so that its lock message can be recognized, and apt-get waits for the lock by itself. When apt-get -f install fails, as on
	// indexes that name versions the mirror no longer has, the indexes are updated and the repair runs once more. apt-get update doesn't wait for
	// the lock of the package lists, so the update retries while another apt run holds it, as the OS dependency installations do.
	// An interrupted dpkg run has replaced the files of the packages it unpacked, so a container with an external kernel restarts as after installed
	// patches when dpkg --configure -a had work once it held the lock (a lock that stays held leaves the decision to apt-get), when apt-get -f install
	// unpacked or configured packages, as it reinstalls a package that the interrupted run left half installed, or when the repair failed. The checks
	// before it can see the update journal of an administrator's package manager run in progress, which leaves no work when it finishes. A run
	// interrupted after it configured every package leaves only journal entries, which dpkg applies silently, without a restart. The launch builds
	// the error of a failed repair from standard error, so the end of the output of the failed apt-get goes there, and the markers stay on standard
	// output.
	TCFuture<void> CHostMonitor::CInternal::f_Patch_RepairDpkg()
	{
#ifndef DPlatformFamily_Linux
		co_return {};
#else
		auto RepairResult = co_await f_RunApt
			(
				"/bin/sh"
				,
				{
					"-c"
					, "if [ -n \"$(dpkg --audit 2>&1)\" ] || ls -A /var/lib/dpkg/updates 2>/dev/null | grep -qx '[0-9][0-9]*'; then\n"
					"	Attempt=0\n"
					"	while ! Output=\"$(LC_ALL=C dpkg --force-confdef --force-confold --configure -a </dev/null 2>&1)\"; do\n"
					"		case \"$Output\" in\n"
					"			*\"locked by \"*) ;;\n"
					"			*) break;;\n"
					"		esac\n"
					"		Attempt=$((Attempt + 1))\n"
					"		if [ $Attempt -ge 60 ]; then\n"
					"			break\n"
					"		fi\n"
					"		sleep 10\n"
					"	done\n"
					"	printf '%s\\n' \"$Output\"\n"
					"	if [ $Attempt -lt 60 ] && [ -n \"$Output\" ]; then\n"
					"		echo MalterlibDpkgRepairHadWork\n"
					"	fi\n"
					"	Fix() {\n"
					"		FixOutput=\"$(LC_ALL=C apt-get -o DPkg::Lock::Timeout=600 -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold \\\n"
					"			-f install --yes --no-remove </dev/null 2>&1)\"\n"
					"		FixStatus=$?\n"
					"		printf '%s\\n' \"$FixOutput\"\n"
					"		if [ $FixStatus -ne 0 ]; then\n"
					"			printf '%s\\n' \"$FixOutput\" | tail -n 20 >&2\n"
					"		fi\n"
					"		if printf '%s\\n' \"$FixOutput\" | grep -q -e '^Unpacking ' -e '^Setting up '; then\n"
					"			echo MalterlibDpkgRepairHadWork\n"
					"		fi\n"
					"		return $FixStatus\n"
					"	}\n"
					"	if ! Fix; then\n"
					"		Attempt=0\n"
					"		while ! Output=\"$(apt-get update </dev/null 2>&1)\"; do\n"
					"			Attempt=$((Attempt + 1))\n"
					"			case \"$Output\" in\n"
					"				*/var/lib/apt/lists/lock*) ;;\n"
					"				*) printf '%s\\n' \"$Output\" | tail -n 20 >&2; exit 1;;\n"
					"			esac\n"
					"			if [ $Attempt -ge 60 ]; then\n"
					"				printf '%s\\n' \"$Output\" | tail -n 20 >&2\n"
					"				exit 1\n"
					"			fi\n"
					"			sleep 10\n"
					"		done\n"
					"		printf '%s\\n' \"$Output\"\n"
					"		Fix\n"
					"	fi\n"
					"fi\n"
				}
			)
			.f_Wrap()
		;

		if (m_Config.m_bKernelManagedExternally && (!RepairResult || RepairResult->f_Find("MalterlibDpkgRepairHadWork") >= 0))
			m_bPatchesInstalledWithExternalKernel = true;

		if (!RepairResult)
			co_return RepairResult.f_GetException();

		co_return {};
#endif
	}

	TCFuture<void> CHostMonitor::CInternal::f_Patch_InstallPatches()
	{
#ifndef DPlatformFamily_Linux
		co_return {};
#else
		if (m_Config.m_bRepairPackageManager)
			co_await f_Patch_RepairDpkg();

		co_await f_RunApt("apt-get", {"update"});

		// The settings can be superseded while the repair and the index refresh run, and settings that a newer configuration superseded don't
		// upgrade packages. The end of the patching applies the newer configuration.
		if (m_Config.m_fCheckPatchingAdmitted)
		{
			auto CheckResult = co_await m_Config.m_fCheckPatchingAdmitted().f_Wrap();
			if (!CheckResult)
			{
				DMibLogWithCategory(Malterlib/Cloud/HostMonitor, Warning, "Skipped upgrading packages automatically: {}", CheckResult.f_GetExceptionStr());
				co_return {};
			}
		}

		// dpkg asks about changed configuration files even with --yes, and nothing answers it here. Keep the configuration files that were
		// changed locally and install the new versions of the others.
		co_await f_RunApt("apt-get", {"-o", "Dpkg::Options::=--force-confdef", "-o", "Dpkg::Options::=--force-confold", "dist-upgrade", "--yes"});

		// needrestart looks for stale libraries in services and login sessions. A container without an init system runs processes outside those
		// groups. The upgrade has replaced libraries even if cleanup fails. A failed upgrade sets nothing: a failed download replaces nothing, and
		// packages are trusted to install once dpkg has started replacing files.
		// A successful upgrade counts as installing patches: an OS dependency installation that upgrades every pending package between the
		// patch check and this upgrade isn't a normal path.
		if (m_Config.m_bKernelManagedExternally)
			m_bPatchesInstalledWithExternalKernel = true;

		// The settings can also be superseded while the upgrade runs. Removing packages is a separate change from the upgrade that finished.
		if (m_Config.m_fCheckPatchingAdmitted)
		{
			auto CheckResult = co_await m_Config.m_fCheckPatchingAdmitted().f_Wrap();
			if (!CheckResult)
			{
				DMibLogWithCategory(Malterlib/Cloud/HostMonitor, Warning, "Skipped removing unused packages automatically: {}", CheckResult.f_GetExceptionStr());
				co_return {};
			}
		}

		co_await f_RunApt("apt-get", {"autoremove", "--yes"});

		co_return {};
#endif
	}
}
