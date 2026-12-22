// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Virtualization/VirtualMachine>

#include "Malterlib_Cloud_App_AppManager_EnvironmentActor.h"

namespace NMib::NCloud::NAppManager
{
	struct CVMAgentInstaller : public CActorInternal
	{
		struct CGuest
		{
			CStr m_Address;
			NVirtualization::CMacOSGuestProvisioning m_Provisioning;
		};

		CVMAgentInstaller(CEnvironmentActorOptions const &_Options);

		static CStr fs_GetFingerprint(CStr const &_AgentExecutable);

		TCFuture<bool> f_Install(CGuest _Guest, CStr _AgentExecutable, CStr _ConnectSettings, TCFunction<void (CStr const &_Status)> _fOnStatus);
		TCFuture<CStr> f_FetchAgentLog(CGuest _Guest);
		void f_SetAgentConnected(bool _bConnected);
		void f_Abort();

	private:
		struct CCommand
		{
			CStr m_LogName;
			CStr m_Executable = "/usr/bin/ssh";
			TCVector<CStr> m_Arguments;
			CStrIO m_Input;
			fp64 m_Timeout = 30.0;
			bool m_bLogToStdErr = false;
		};

		struct CCommandResult
		{
			uint32 m_ExitCode = 0;
			CStr m_Output;
		};

		struct CInstallation
		{
			struct CStagedFile
			{
				CStr m_Name;
				CStr m_Contents;
			};

			CStr m_AgentDirectory;
			TCVector<CStr> m_AgentFiles;
			TCVector<CStagedFile> m_StagedFiles;
			CStr m_Command; /// The shell command that installs the agent from the staged files.
		};

		TCFuture<void> fp_WriteAskPassScript();
		TCFuture<CInstallation> fp_PrepareInstallation(CStr _AgentExecutable, CStr _ConnectSettings);
		TCFuture<void> fp_AttemptInstall(CGuest _Guest, TCSharedPointer<CInstallation const> _pInstallation);
		TCFuture<CStr> fp_RunChecked(CGuest _Guest, CCommand _Command, CStr _Failure);
		TCFuture<CCommandResult> fp_Run(CGuest _Guest, CCommand _Command);
		TCFuture<void> fp_WaitForRetry();
		TCVector<CStr> fp_SSHArguments(CGuest const &_Guest, CStr const &_GuestCommand) const;
		CStr fp_AskPassPath() const;
		CStr fp_LogName(ch8 const *_pName) const;

		CEnvironmentActorOptions const &mp_Options;
		TCOptional<TCPromise<void>> mp_RetryWait;
		TCOptional<TCPromise<uint32>> mp_CommandExit;
		bool mp_bAborted = false;
		bool mp_bAgentConnected = false;
	};
}
