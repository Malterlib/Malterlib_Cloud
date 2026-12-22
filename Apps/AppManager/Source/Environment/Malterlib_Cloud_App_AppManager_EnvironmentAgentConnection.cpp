// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	NStr::CStr fg_AppManager_SanitizeGuestText(NStr::CStr const &_Text, umint _MaxLength)
	{
		umint Length = _Text.f_GetLen();
		if (Length > _MaxLength)
		{
			Length = _MaxLength;
			while (Length && (uint8(_Text.f_GetStr()[Length]) & 0xC0) == 0x80)
				--Length;
		}

		ch8 const *pText = _Text.f_GetStr();
		NContainer::TCVector<ch8> Sanitized;
		Sanitized.f_SetLen(Length);
		umint nSanitized = 0;
		for (umint iText = 0; iText < Length; ++iText)
		{
			uint8 Byte = uint8(pText[iText]);
			if (Byte == 0xC2 && iText + 1 < Length && uint8(pText[iText + 1]) >= 0x80 && uint8(pText[iText + 1]) <= 0x9F)
			{
				Sanitized[nSanitized++] = '?';
				++iText;
			}
			else if (Byte == '\r' && iText + 1 < Length && pText[iText + 1] == '\n')
				continue;
			else if ((Byte < 0x20 && Byte != '\n' && Byte != '\t') || Byte == 0x7F)
				Sanitized[nSanitized++] = '?';
			else
				Sanitized[nSanitized++] = ch8(Byte);
		}

		return NStr::CStr(Sanitized.f_GetArray(), nSanitized);
	}

	// Sanitize guest error text and limit its size. Keep both the operation that failed at the start and the details at the end.
	NStr::CStr fg_AppManager_SanitizeGuestError(NStr::CStr const &_Error, umint _MaxLength)
	{
		using namespace NStr;

		umint Length = _Error.f_GetLen();
		if (Length <= _MaxLength)
			return fg_AppManager_SanitizeGuestText(_Error, _MaxLength);

		umint StartLength = _MaxLength / 4;
		umint iEnd = Length - (_MaxLength - StartLength);
		while (iEnd < Length && (uint8(_Error.f_GetStr()[iEnd]) & 0xC0) == 0x80)
			++iEnd;

		return "{}\n...\n{}"_f << fg_AppManager_SanitizeGuestText(_Error, StartLength) << fg_AppManager_SanitizeGuestText(_Error.f_Extract(iEnd), _MaxLength);
	}
}

namespace NMib::NCloud::NAppManager
{
	void CAppManagerActor::CEnvironmentManager::fp_SendEnvironmentAgentConfig(CEnvironment &_Environment)
	{
		if (!_Environment.m_AgentInterface)
			return;

		CAppManagerEnvironmentInterface::CAgentConfig AgentConfig;

		// The agent installs the OS dependencies of its own application inside the environment. Reading installed version info makes them
		// available even if metadata settings were disabled when the distribution was added. After the agent application changes, the running
		// agent installs the dependencies of its replacement, which it needs at the restart. A Local agent installs them on the host without the
		// host access permission, as a host application installs its own: they come from the trusted package of an installed application, which
		// configuring the environment needs access to.
		auto pAgentApplication = fp_FindEnvironmentAgentApplication(_Environment);
		if (pAgentApplication)
		{
			try
			{
				CApplicationSettings VersionInfoSettings;
				EApplicationSetting ChangedSettings = EApplicationSetting_None;
				VersionInfoSettings.f_FromVersionInfo(pAgentApplication->m_LastInstalledVersionInfo, ChangedSettings);
				AgentConfig.m_AgentOSDependencies = fg_Move(VersionInfoSettings.m_OSDependencies);
			}
			catch (CException const &_Exception)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Error
						, "Failed to read the OS dependencies of agent application '{}' from its version info: {}"
						, pAgentApplication->m_Name
						, _Exception
					)
				;
			}
		}

		if (!_Environment.m_Settings.m_OSDependencies.f_IsEmpty())
			AgentConfig.m_OSDependencies["*"].f_Insert(_Environment.m_Settings.m_OSDependencies);

		auto *pFindEnvironment = m_Environments.f_FindEqual(_Environment.m_Name);
		if (!pFindEnvironment)
			return;

		TCSharedPointer<CEnvironment> pEnvironment = *pFindEnvironment;

		++pEnvironment->m_nPendingAgentConfigurations;
		umint Sequence = ++pEnvironment->m_AgentConfigurationSequence;
		pEnvironment->f_EndWithAgent<void>
			(
				[&]
				{
					return pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_ConfigureAgent)
						(fg_Move(AgentConfig))
						.f_Timeout(60.0 * 60.0, "Timed out configuring the environment agent (1 hour)")
					;
				}
			)
			> [pEnvironment, Sequence](TCAsyncResult<void> &&_Result)
			{
				CStr Error = _Result ? CStr() : fg_AppManager_SanitizeGuestError(_Result.f_GetExceptionStr(), 16 * 1024);
				if (!_Result)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to configure the agent of environment '{}': {}", pEnvironment->m_Name, Error);

				// Keep only the newest configuration result even if replies arrive out of order.
				if (Sequence == pEnvironment->m_AgentConfigurationSequence)
					pEnvironment->m_AgentConfigurationError = fg_Move(Error);

				if (--pEnvironment->m_nPendingAgentConfigurations)
					return;

				auto OnConfigured = fg_Move(pEnvironment->m_OnAgentConfigured);
				for (auto &Promise : OnConfigured)
				{
					if (pEnvironment->m_AgentConfigurationError.f_IsEmpty())
						Promise.f_SetResult();
					else
						Promise.f_SetException(DMibErrorInstance(pEnvironment->m_AgentConfigurationError));
				}
			}
		;
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_WaitForEnvironmentAgentConfiguration(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (!_pEnvironment->m_AgentConfigurationError.f_IsEmpty() && !_pEnvironment->m_nPendingAgentConfigurations)
			fp_SendEnvironmentAgentConfig(*_pEnvironment);

		co_await fp_WaitForPendingAgentConfigurations(_pEnvironment);

		// Recheck the latest configuration result after resuming because another request can fail in between.
		if (!_pEnvironment->m_AgentConfigurationError.f_IsEmpty() && !_pEnvironment->m_nPendingAgentConfigurations)
			co_return DMibErrorInstance(_pEnvironment->m_AgentConfigurationError);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_WaitForPendingAgentConfigurations(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (_pEnvironment->m_nPendingAgentConfigurations)
			co_await _pEnvironment->m_OnAgentConfigured.f_Insert().f_Future();

		co_return {};
	}

	auto CAppManagerActor::CEnvironmentManager::f_OnEnvironmentAgentConnected
		(
			TCSharedPointer<CEnvironment> _pEnvironment
			, TCDistributedActorInterface<CAppManagerEnvironmentInterface> _Interface
		)
		-> TCFuture<void>
	{
		if (_pEnvironment->m_bDeleted || _pEnvironment->m_bStopping || _pEnvironment->m_bForceStopped)
			co_return {};

		_pEnvironment->m_AgentInterface = fg_Move(_Interface);
		_pEnvironment->m_AgentLostError.f_Clear();

		fp_SendEnvironmentAgentConfig(*_pEnvironment);

		_pEnvironment->m_bStarted = true;

		_pEnvironment->f_SetStatus("Running", CAppManagerInterface::EStatusSeverity_None);

		auto OnAgentConnected = fg_Move(_pEnvironment->m_OnAgentConnected);
		for (auto &Promise : OnAgentConnected)
			Promise.f_SetResult();

		co_return {};
	}

	void CAppManagerActor::CEnvironmentManager::f_OnEnvironmentAgentDisconnected(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		bool bWasStarted = _pEnvironment->m_bStarted;

		_pEnvironment->m_bStarted = false;

		if (_pEnvironment->m_AgentInterface)
		{
			_pEnvironment->m_AgentInterface.f_Destroy() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy the interface of a disconnected environment agent");
			_pEnvironment->m_AgentInterface.f_Clear();
		}
		if (_pEnvironment->m_AgentAppInterface)
		{
			_pEnvironment->m_AgentAppInterface.f_Destroy() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy the application interface of a disconnected environment agent");
			_pEnvironment->m_AgentAppInterface.f_Clear();
		}
		_pEnvironment->m_AgentHostID = {};

		// Clear the last update report when the agent disconnects. The agent reports any still-running install again after reconnecting.
		_pEnvironment->m_AgentUpdateInProgress = {};

		if (!_pEnvironment->m_bStopping && bWasStarted)
			_pEnvironment->f_SetStatus("Agent disconnected", CAppManagerInterface::EStatusSeverity_Error);

		TCVector<TCSharedPointer<CApplication>> RelaunchApplications;
		for (auto &pApplication : mp_pThis->mp_Applications)
		{
			if (pApplication->m_pLaunchedEnvironment != _pEnvironment)
				continue;

			pApplication->f_Clear();

			// Discard the interface when the agent disconnects so a later stop cannot wait on the application's old pre-stop hook.
			mp_pThis->fp_DiscardPreviousAppInterface(*pApplication);

			mp_pThis->fp_AbortPendingDistributedAppWaits(*pApplication, "Environment '{}' agent disconnected"_f << _pEnvironment->m_Name);

			if (!_pEnvironment->m_bStopping && !pApplication->m_bStopped && !pApplication->m_bDeleted)
			{
				mp_pThis->fp_ScheduleRelaunchApp(pApplication);
				RelaunchApplications.f_Insert(pApplication);
			}
		}

		// Tear down an instance after its agent disconnects. The instance can still run applications or package operations after the
		// connection is lost. Delay automatic starts so repeated disconnects do not cause immediate restarts.
		if (!_pEnvironment->m_bStopping && !_pEnvironment->m_bStarting && !_pEnvironment->m_bDeleted)
		{
			++_pEnvironment->m_nAutoStartDelays;
			fp_StopEnvironmentInternal(_pEnvironment) > [this, _pEnvironment](TCAsyncResult<void> &&_Result)
				{
					if (!_Result)
					{
						DMibLogWithCategory
							(
								Malterlib/Cloud/AppManager
								, Error
								, "Failed to stop environment '{}' after its agent disconnected: {}"
								, _pEnvironment->m_Name
								, _Result.f_GetExceptionStr()
							)
						;
					}

					// If teardown overlapped a launch or a start request, retry dependency processing after the environment is safe to
					// start again.
					if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
						mp_pThis->fp_UpdateApplicationDependencies();

					fp_EndAutoStartDelayLater(_pEnvironment);
				}
			;
		}

		// Start teardown before publishing the error because the status change can trigger another launch.
		for (auto &pApplication : RelaunchApplications)
		{
			mp_pThis->fp_AppLaunchStateChanged
				(
					pApplication
					, "Environment '{}' stopped unexpectedly. Waiting to retry launching."_f << _pEnvironment->m_Name
					, CAppManagerInterface::EStatusSeverity_Error
				)
			;
		}
	}

	auto CAppManagerActor::CEnvironmentManager::f_RegisterAgentAppInterface
		(
			TCDistributedActorInterfaceWithID<CDistributedAppInterfaceClient> &o_ClientInterface
			, TCOptional<CStr> const &_LaunchID
			, CCallingHostInfo const &_CallingHostInfo
		)
		-> CActorSubscription
	{
		auto HostID = _CallingHostInfo.f_GetRealHostID();

		// Allow an already known agent to reconnect by its recorded host ID.
		for (auto &pEnvironment : m_Environments)
		{
			bool bMatch = _LaunchID && !pEnvironment->m_LaunchID.f_IsEmpty() && pEnvironment->m_LaunchID == *_LaunchID;
			if (!bMatch)
				bMatch = !pEnvironment->m_AgentHostID.f_IsEmpty() && pEnvironment->m_AgentHostID == HostID;

			if (!bMatch)
				continue;

			pEnvironment->m_AgentAppInterface = fg_Move(o_ClientInterface);
			pEnvironment->m_AgentHostID = HostID;

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment agent for '{}' registered from host '{}'", pEnvironment->m_Name, _CallingHostInfo.f_GetHostInfo().f_GetDesc());

			return g_ActorSubscription / [pEnvironment, AssignSequence = ++pEnvironment->m_AgentAppInterfaceAssignSequence, HostInfo = _CallingHostInfo.f_GetHostInfo()]() -> TCFuture<void>
				{
					if (pEnvironment->m_bDeleted || AssignSequence != pEnvironment->m_AgentAppInterfaceAssignSequence)
						co_return {};

					TCFuture<void> DestroyFuture = pEnvironment->m_AgentAppInterface.f_Destroy();
					pEnvironment->m_AgentAppInterface.f_Clear();

					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment agent registration ended. {}", HostInfo.f_GetDesc());

					co_await fg_Move(DestroyFuture);
					co_return {};
				}
			;
		}

		return {};
	}
}
