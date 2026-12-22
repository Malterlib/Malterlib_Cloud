// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	namespace
	{
		NStr::CStr fg_SanitizeHostNameLabel(NStr::CStr const &_Name)
		{
			NStr::CStr Sanitized;
			for (ch8 const *pChar = _Name.f_GetStr(); *pChar; ++pChar)
			{
				ch8 Char = *pChar;
				bool bValid = (Char >= 'a' && Char <= 'z') || (Char >= 'A' && Char <= 'Z') || (Char >= '0' && Char <= '9') || Char == '-';

				ch8 Append[2] = {bValid ? Char : ch8('-'), 0};
				Sanitized += Append;
			}

			while (Sanitized.f_StartsWith("-"))
				Sanitized = Sanitized.f_Extract(1);
			while (Sanitized.f_EndsWith("-"))
				Sanitized = Sanitized.f_Left(Sanitized.f_GetLen() - 1);

			return Sanitized;
		}
	}

	// Form one DNS label of at most 63 bytes from the computer and environment names. Include a hash when shortening so labels with the
	// same prefix can stay distinct.
	NStr::CStr fg_AppManager_EnvironmentHostName(NStr::CStr const &_ComputerName, NStr::CStr const &_EnvironmentName)
	{
		using namespace NStr;

		constexpr umint c_MaxLabelLength = 63;
		constexpr umint c_MaxEnvironmentLength = c_MaxLabelLength - 17;

		CStr FullComputer = fg_SanitizeHostNameLabel(_ComputerName);
		CStr Environment = fg_SanitizeHostNameLabel(_EnvironmentName);
		if
		(
			Environment != _EnvironmentName
			|| Environment.f_GetLen() > c_MaxEnvironmentLength
			|| (!FullComputer.f_IsEmpty() && FullComputer.f_GetLen() + 1 + Environment.f_GetLen() > c_MaxLabelLength)
		)
		{
			CStr HashData = _ComputerName + "\n" + _EnvironmentName;
			CStr Hash = NCryptography::CHash_SHA256::fs_DigestFromData(HashData.f_GetStr(), HashData.f_GetLen()).f_GetString().f_Left(12);
			if (Environment.f_GetLen() + 1 + Hash.f_GetLen() > c_MaxEnvironmentLength)
				Environment = fg_SanitizeHostNameLabel(Environment.f_Left(c_MaxEnvironmentLength - 1 - Hash.f_GetLen()));

			Environment = Environment.f_IsEmpty() ? Hash : CStr("{}-{}"_f << Environment << Hash);
		}

		CStr Computer = fg_SanitizeHostNameLabel(FullComputer.f_Left(c_MaxLabelLength - Environment.f_GetLen() - 1));
		if (Computer.f_IsEmpty())
			return Environment;

		return "{}-{}"_f << Computer << Environment;
	}

	NStr::CStr fg_AppManager_EnvironmentAgentAutoUpdateConfig(bool _bAgentPatchesOS, NEncoding::CEJsonSortedYaml const &_HostConfig)
	{
		using namespace NMib::NEncoding;

		if (!_bAgentPatchesOS)
			return {};

		if (auto pAutoUpdate = _HostConfig.f_GetMember("AutoUpdate", EJsonType_Object))
			return CEJsonSorted::fs_FromCompatible(*pAutoUpdate).f_ToString();

		return {};
	}

	bool fg_AppManager_EnvironmentAgentAutomaticReboot(bool _bAgentPatchesOS, NEncoding::CEJsonSortedYaml const &_HostConfig)
	{
		using namespace NMib::NEncoding;

		if (!_bAgentPatchesOS)
			return false;

		if (auto pAutoUpdate = _HostConfig.f_GetMember("AutoUpdate", EJsonType_Object))
			return pAutoUpdate->f_GetMemberValue("AutomaticReboot", false).f_Boolean();

		return false;
	}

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
	CStr CAppManagerActor::CEnvironmentManager::fp_GetEnvironmentHostName(CEnvironment const &_Environment, CStr &o_Error)
	{
		auto &Settings = _Environment.m_Settings;
		auto Traits = Settings.f_Traits();

		if (!Traits.m_bRunsInGuest)
			return {};

		if (Traits.m_bHasContainer && fg_AppManager_ContainerSharesHostName(Settings.m_ContainerExtraArguments, Settings.m_ContainerNetwork))
			return {};

		// The Apple runtime names the guest after the container. Its default capabilities do not allow the agent to change that name.
		if (Traits.m_bHasContainer && f_GetContainerRuntime(_Environment).f_IsAppleContainer())
			return {};

		// Set the container hostname at creation. Exclude it from the reuse comparison so a computer rename does not force recreation. A VM
		// agent reads its name at daemon startup.
		try
		{
			return fg_AppManager_EnvironmentHostName(NProcess::NPlatform::fg_Process_GetComputerName(), _Environment.m_Name);
		}
		catch (CException const &_Exception)
		{
			o_Error = "Failed to get the computer name for the host name of environment '{}': {}"_f << _Environment.m_Name << _Exception;
			return {};
		}
	}

	void CAppManagerActor::CEnvironmentManager::fp_SendEnvironmentAgentConfig(CEnvironment &_Environment)
	{
		if (!_Environment.m_AgentInterface)
			return;

		CAppManagerEnvironmentInterface::CAgentConfig AgentConfig;

		AgentConfig.m_AutoUpdateConfig = fg_AppManager_EnvironmentAgentAutoUpdateConfig(_Environment.m_Settings.f_Traits().m_bAgentPatchesOS, mp_pThis->mp_State.m_ConfigDatabase.m_Data);

		// Use the configured agent source's package metadata. Its host-side application settings can omit the tools the guest monitor
		// needs.
		auto pAgentApplication = fp_FindEnvironmentAgentApplication(_Environment);
		if (pAgentApplication && !_Environment.m_Settings.f_Traits().m_bReadOnlyRoot)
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

		pEnvironment->m_LastAgentConfigurationStart = CAppManagerGuestDeferral::fs_Now();
		if (!pEnvironment->m_nPendingAgentConfigurations)
			pEnvironment->m_AgentConfigurationDeferral.f_Update(true, pEnvironment->m_LastAgentConfigurationStart);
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

				pEnvironment->m_AgentConfigurationDeferral.f_Update(false, CAppManagerGuestDeferral::fs_Now());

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

	// For a guest, use the later of the current deferral deadline and one limit after the newest request. A shared deadline supplied by the
	// caller can shorten that wait.
	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_WaitForPendingAgentConfigurations(TCSharedPointer<CEnvironment> _pEnvironment, TCOptional<fp64> _GuestDeferralsEnd)
	{
		if (!_pEnvironment->m_nPendingAgentConfigurations)
			co_return {};

		if (!_pEnvironment->m_Settings.f_Traits().m_bRunsInGuest)
		{
			co_await _pEnvironment->m_OnAgentConfigured.f_Insert().f_Future();
			co_return {};
		}

		CStr TimeoutError = "The agent of environment '{}' did not finish its configuration within the limit of guest deferrals"_f << _pEnvironment->m_Name;
		fp64 End = fg_Max(_pEnvironment->m_AgentConfigurationDeferral.f_End(), _pEnvironment->m_LastAgentConfigurationStart + CAppManagerGuestDeferral::mc_LimitSeconds);
		if (_GuestDeferralsEnd)
			End = fg_Min(End, *_GuestDeferralsEnd);
		fp64 Remaining = End - CAppManagerGuestDeferral::fs_Now();

		if (Remaining < 0.001)
			co_return DMibErrorInstance(TimeoutError);

		co_await _pEnvironment->m_OnAgentConfigured.f_Insert().f_Future().f_Timeout(Remaining, TimeoutError);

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
		if (_pEnvironment->m_Actor)
			_pEnvironment->m_Actor(&CEnvironmentActor::f_SetAgentConnected, true) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to report the connected agent to its environment");

		_pEnvironment->m_bLastStartFailed = false;
		_pEnvironment->f_SetStatus("Running", CAppManagerInterface::EStatusSeverity_None);

		auto OnAgentConnected = fg_Move(_pEnvironment->m_OnAgentConnected);
		for (auto &Promise : OnAgentConnected)
			Promise.f_SetResult();

		// A windowed VM can register outside the usual start coroutine. Recheck dependencies on registration so waiting applications can
		// launch.
		if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
		{
			if (_pEnvironment->m_bWindowOpen)
				mp_pThis->fp_UpdateApplicationDependencies();
			else if (mp_pThis->mp_bPendingAutoUpdate)
				mp_pThis->fp_AutoUpdate_Update(false);
		}

		co_return {};
	}

	void CAppManagerActor::CEnvironmentManager::f_OnEnvironmentAgentDisconnected(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		bool bWasStarted = _pEnvironment->m_bStarted;

		_pEnvironment->m_bStarted = false;
		if (bWasStarted && _pEnvironment->m_Actor)
		{
			_pEnvironment->m_Actor(&CEnvironmentActor::f_SetAgentConnected, false)
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to report the disconnected agent to its environment")
			;
		}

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
		_pEnvironment->f_SetAgentUpdateInProgress({});

		if (!_pEnvironment->m_bStopping && bWasStarted)
			_pEnvironment->f_SetStatus("Agent disconnected", CAppManagerInterface::EStatusSeverity_Error);

		// Check the Colima VM on its next runtime use because it can exit along with an agent.
		if (!_pEnvironment->m_bStopping && f_UsesColimaSystem(_pEnvironment))
			mp_ColimaSystem(&CColimaSystemActor::f_CheckAtNextUse) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to request a check of the colima system");

		f_OnEnvironmentAgentLost(_pEnvironment, "Environment '{}' agent disconnected"_f << _pEnvironment->m_Name);

		TCVector<TCSharedPointer<CApplication>> RelaunchApplications;
		for (auto &pApplication : mp_pThis->mp_Applications)
		{
			if (pApplication->m_pLaunchedEnvironment != _pEnvironment)
				continue;

			pApplication->f_Clear();

			// Applications in a virtual machine in a window run on and keep their own connection. The agent hands the process over again when it
			// reconnects, but the application then doesn't register again.
			if (!_pEnvironment->m_bWindowOpen || _pEnvironment->m_Actor)
				mp_pThis->fp_DiscardPreviousAppInterface(*pApplication);
			else
				pApplication->m_bDistributedStartupFinished = true; // The end of a launch would clear the interface, also one that registers until then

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
