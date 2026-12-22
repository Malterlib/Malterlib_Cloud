// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	// Let the settings batch start the environments it stopped after its stop pass. An earlier start could apply shared VM changes
	// prematurely.
	bool CAppManagerActor::CEnvironmentManager::f_EnvironmentWaitsForSettingsRestart(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		return _pEnvironment->m_bSettingsRestartPending || (m_nColimaSettingsBatches && f_UsesColimaSystem(_pEnvironment));
	}

	auto CAppManagerActor::CEnvironmentManager::f_RestartEnvironmentsForSettings
		(
			TCVector<TCSharedPointer<CEnvironment>> _Environments
			, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine
			, bool _bConnected
		)
		-> TCFuture<uint32>
	{
		uint32 Status = 0;
		bool bConnected = _bConnected;
		TCVector<TCSharedPointer<CEnvironment>> Stopped;

		auto UpdateDependencies = g_OnScopeExit / [this, bEnvironments = !_Environments.f_IsEmpty()]
			{
				if (bEnvironments && !mp_pThis->mp_Shutdown.f_IsShuttingDown())
					mp_pThis->fp_UpdateApplicationDependencies();
			}
		;

		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
		for (auto &pEnvironment : _Environments)
			pFileApplyClosure->f_AddEnvironment(pEnvironment);

		for (auto &pEnvironment : _Environments)
		{
			bConnected = co_await mp_pThis->fp_CommandLineProgress(_pCommandLine, bConnected, "Stopping environment '{}'\n"_f << pEnvironment->m_Name, false);

			auto StopResult = co_await fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure).f_Wrap();
			if (StopResult)
			{
				// Close update admission after the idle wait and recheck because another operation could have started before this actor
				// turn.
				auto UpdateAdmissionClosed = pEnvironment->f_CloseUpdateAdmission();

				// Reserve the environment for the batch before draining admitted updates, then keep the reservation through its stop.
				pEnvironment->m_bSettingsRestartPending = true;

				StopResult = co_await fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure).f_Wrap();

				// Leave a VM that a window client acquired during the waits. The client session can restore its earlier startup state when
				// it closes.
				if (StopResult && pEnvironment->m_bWindowOpen)
				{
					// Restore admission before sending progress because a client's output can block.
					UpdateAdmissionClosed.f_Release();
					pEnvironment->m_bSettingsRestartPending = false;
					pFileApplyClosure->f_RemoveEnvironment(pEnvironment);
					bConnected = co_await mp_pThis->fp_CommandLineProgress
						(
							_pCommandLine
							, bConnected
							, "Skipped environment '{}', which is open in a window\n"_f << pEnvironment->m_Name
							, false
						)
					;
					continue;
				}

				// Recheck removal before stopping a saved entry because a new environment can reuse the same runtime name.
				if (StopResult && pEnvironment->m_bDeleted)
				{
					pEnvironment->m_bSettingsRestartPending = false;
					pFileApplyClosure->f_RemoveEnvironment(pEnvironment);
					bConnected = co_await mp_pThis->fp_CommandLineProgress(_pCommandLine, bConnected, "Skipped environment '{}', which was removed\n"_f << pEnvironment->m_Name, false);
					continue;
				}

				if (StopResult)
					StopResult = co_await fp_StopEnvironmentInternal(pEnvironment).f_Wrap();

				if (!StopResult)
					pEnvironment->m_bSettingsRestartPending = false;
			}

			if (!StopResult)
			{
				pFileApplyClosure->f_RemoveEnvironment(pEnvironment);
				bConnected = co_await mp_pThis->fp_CommandLineProgress
					(
						_pCommandLine
						, bConnected
						, "Failed to stop environment '{}': {}\n"_f << pEnvironment->m_Name << StopResult.f_GetExceptionStr()
						, true
					)
				;
				Status = 1;
				continue;
			}

			pEnvironment->m_bSettingsRestartPending = true;
			Stopped.f_Insert(pEnvironment);

			pFileApplyClosure->f_RemoveEnvironment(pEnvironment);
		}

		pFileApplyClosure.f_Clear();

		umint nHandled = 0;
		auto ClearRestartPending = g_OnScopeExit / [&Stopped, &nHandled]
			{
				for (umint iEnvironment = nHandled; iEnvironment < Stopped.f_GetLen(); ++iEnvironment)
					Stopped[iEnvironment]->m_bSettingsRestartPending = false;
			}
		;

		for (auto &pEnvironment : Stopped)
		{
			// Clear the pending flag and check the environment immediately before starting it so a window session cannot take the image
			// between the check and the start.
			pEnvironment->m_bSettingsRestartPending = false;
			++nHandled;

			if (pEnvironment->m_bDeleted || pEnvironment->m_bStoppedManually)
			{
				bConnected = co_await mp_pThis->fp_CommandLineProgress
					(
						_pCommandLine
						, bConnected
						, "Skipped environment '{}', which was removed or stopped manually\n"_f << pEnvironment->m_Name
						, false
					)
				;
				continue;
			}

			if (pEnvironment->m_bWindowOpen)
			{
				pEnvironment->m_bRestartAfterWindow = true;
				bConnected = co_await mp_pThis->fp_CommandLineProgress(_pCommandLine, bConnected, "Skipped environment '{}', which is open in a window\n"_f << pEnvironment->m_Name, false);
				continue;
			}

			auto StartFuture = f_EnsureEnvironmentStarted(pEnvironment);
			bConnected = co_await mp_pThis->fp_CommandLineProgress(_pCommandLine, bConnected, "Starting environment '{}'\n"_f << pEnvironment->m_Name, false);

			auto StartResult = co_await fg_Move(StartFuture).f_Wrap();
			if (!StartResult)
			{
				bConnected = co_await mp_pThis->fp_CommandLineProgress
					(
						_pCommandLine
						, bConnected
						, "Failed to start environment '{}': {}\n"_f << pEnvironment->m_Name << StartResult.f_GetExceptionStr()
						, true
					)
				;
				Status = 1;
			}
		}

		co_return Status;
	}
}
