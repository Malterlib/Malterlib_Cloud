// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Concurrency/ActorFunctor>
#include <Mib/Concurrency/ActorSequencerActor>

#include "Malterlib_Cloud_App_AppManager_ProcessLauncher.h"

namespace NMib::NCloud::NAppManager
{
	struct COSDependencyInstallerActor : public NConcurrency::CActor
	{
		using CDependencies = NContainer::TCMap<NStr::CStr, NContainer::TCVector<NStr::CStr>>;

		struct COptions
		{
			NStr::CStr m_WorkingDirectory;
			NConcurrency::TCActor<CProcessLauncherActor> m_Launcher;
			NConcurrency::TCActorFunctor<NConcurrency::TCFuture<NConcurrency::CActorSubscription> ()> m_fAdmitInstall; // The install holds the returned admission subscription until it ends.
		};

		COSDependencyInstallerActor(COptions &&_Options);

		NConcurrency::TCFuture<void> f_Install(CDependencies _Dependencies, NConcurrency::TCActorFunctor<NConcurrency::TCFuture<void> ()> _fOnInstall);
		NConcurrency::TCFuture<NConcurrency::CActorSubscription> f_TakePackageManagerTurn();

	protected:
		NConcurrency::TCFuture<void> fp_Destroy() override;

	private:
		static NStr::CStr fsp_Fingerprint(CDependencies const &_Dependencies);

		NConcurrency::TCFuture<void> fp_RunInstallScript(NContainer::TCVector<NStr::CStr> _ShellArguments);

		COptions mp_Options;
		NConcurrency::CSequencer mp_PackageManagerTurns{"AppManager OSDependencies"};
		NContainer::TCSet<NStr::CStr> mp_InstalledFingerprints;
	};
}
