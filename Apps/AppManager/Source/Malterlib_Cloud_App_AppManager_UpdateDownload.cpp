// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Cryptography/RandomID>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	auto fg_AppManager_UpdateRunAsUserPassword
		(
			NStr::CStr const &_RunAsUser
			, bool _bAccountExists
			, NStr::CStrSecure const &_SuppliedPassword
			, NStr::CStrSecure const &_ApplicationPassword
			, NContainer::TCMap<NStr::CStr, NStr::CStrSecure> &o_GeneratedPasswords
		)
		-> NStr::CStrSecure
	{
		if (!_SuppliedPassword.f_IsEmpty())
		{
			o_GeneratedPasswords.f_Remove(_RunAsUser);
			return _SuppliedPassword;
		}

		if (_bAccountExists)
		{
			if (!_ApplicationPassword.f_IsEmpty())
			{
				o_GeneratedPasswords.f_Remove(_RunAsUser);
				return _ApplicationPassword;
			}

			if (auto *pGeneratedPassword = o_GeneratedPasswords.f_FindEqual(_RunAsUser))
				return *pGeneratedPassword;

			return {};
		}

		if (!_ApplicationPassword.f_IsEmpty())
			return _ApplicationPassword;

		auto &GeneratedPassword = o_GeneratedPasswords[_RunAsUser];
		if (GeneratedPassword.f_IsEmpty())
			GeneratedPassword = NCryptography::fg_HighEntropyRandomID("23456789ABCDEFGHJKLMNPQRSTWXYZabcdefghijkmnopqrstuvwxyz&=*!@~^") + "2Dg&";

		return GeneratedPassword;
	}
}

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::fp_UpdateApplication_ReadPackageVersion(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState) -> TCFuture<CVersionManager::CVersionInformation>
	{
		auto &State = *_pState;

		CStr AgentPlatform = State.m_pApplication->f_AgentDistributionPlatform();

		// The operator must keep the package unchanged between reading its metadata and unpacking its files.
		auto PackageInfo = co_await
			(
				fp_ReadPackageVersionInfo(State.m_SourcePath, State.m_pApplication->m_Settings.m_UpdateTags, State.m_pApplication) % "Failed to read the package's version metadata"
			)
		;

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		// Preserve the installed build time on reinstall because copying a package can change its file times. Replace a placeholder
		// epoch with the time from the metadata reader.
		auto &Installed = *State.m_pApplication;
		if (PackageInfo.m_VersionID == Installed.m_LastInstalledVersion && Installed.m_LastInstalledVersionInfo.m_Time != CTimeConvert::fs_FromUnixMilliseconds(0))
		{
			if (PackageInfo.m_VersionInfo.m_Time != Installed.m_LastInstalledVersionInfo.m_Time)
				PackageInfo.m_VersionInfo.m_RetrySequence = 0; // The sequence belongs to the build with the other time

			PackageInfo.m_VersionInfo.m_Time = Installed.m_LastInstalledVersionInfo.m_Time;
		}

		auto &LastTriedInfo = Installed.m_LastTriedInstalledVersionInfo;
		if (PackageInfo.m_VersionID == Installed.m_LastTriedInstalledVersion && PackageInfo.m_VersionInfo.m_Time == LastTriedInfo.m_Time)
			PackageInfo.m_VersionInfo.m_RetrySequence = fg_Max(PackageInfo.m_VersionInfo.m_RetrySequence, LastTriedInfo.m_RetrySequence);

		// A package's application name must match the configured update source. CloudClient can publish under an alias without changing the
		// name inside the package.
		auto &VersionManagerApplication = State.m_pApplication->m_Settings.m_VersionManagerApplication;
		if (!VersionManagerApplication.f_IsEmpty() && PackageInfo.m_Application != VersionManagerApplication)
		{
			co_return DMibErrorInstance
				(
					"The package is for application '{}', but application '{}' updates from version manager application '{}'"_f
					<< PackageInfo.m_Application
					<< State.m_pApplication->m_Name
					<< VersionManagerApplication
				)
			;
		}

		if (!AgentPlatform.f_IsEmpty() && PackageInfo.m_VersionID.m_Platform != AgentPlatform)
		{
			co_return DMibErrorInstance
				(
					"The package is for platform '{}', but application '{}' provides the agent for platform '{}'"_f
					<< PackageInfo.m_VersionID.m_Platform
					<< State.m_pApplication->m_Name
					<< AgentPlatform
				)
			;
		}

		State.m_VersionID = PackageInfo.m_VersionID;
		State.m_VersionTime = PackageInfo.m_VersionInfo.m_Time;

		State.m_VersionRetrySequence = PackageInfo.m_VersionInfo.m_RetrySequence;

		co_return fg_Move(PackageInfo.m_VersionInfo);
	}

	auto CAppManagerActor::fp_UpdateApplication_Download(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState) -> TCFuture<CVersionManager::CVersionInformation>
	{
		auto &State = *_pState;

		State.m_fOnInfo(fg_Format("Downloading version '{}' from version managers", State.m_VersionID));

		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_DownloadVersion, {});

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		CEnvironmentLease DownloadStaging;

		if (State.m_pRemoteStorageEnvironment)
		{
			if (CStr Error = mp_pEnvironmentManager->f_CheckEnvironmentStagingStorage(*State.m_pRemoteStorageEnvironment); !Error.f_IsEmpty())
			{
				State.m_bRefusedBeforeStop = true;
				co_return DMibErrorInstance(Error);
			}

			DownloadStaging = State.m_pRemoteStorageEnvironment->f_HoldForHostStaging();
		}

		CStr DownloadDirectoryRoot;
		if (State.m_pRemoteStorageEnvironment)
			DownloadDirectoryRoot = mp_pEnvironmentManager->f_GetEnvironmentStorageDirectory(*State.m_pRemoteStorageEnvironment) / ".AppStage" / State.m_pApplication->m_Name / "Download";
		else
			DownloadDirectoryRoot = State.m_pApplication->f_GetDirectory() / "TempVersionDownload";
		CStr DownloadDirectory = DownloadDirectoryRoot / fg_FastRandomID();
		State.m_SourcePath = DownloadDirectory;
		State.m_AllowSourceExist[DownloadDirectoryRoot];

		State.m_DownloadDirectoryCleanup = g_BlockingActorSubscription / [DownloadDirectory, pDeleted = State.m_pApplication->m_pDeletedFlag]
			{
				fsp_CleanUpStagingDirectory(DownloadDirectory, !pDeleted->f_Load());
			}
		;

		auto DownloadResult = co_await fp_DownloadApplication(State.m_pApplication->m_Settings.m_VersionManagerApplication, State.m_VersionID, DownloadDirectory, State.m_pApplication)
			.f_Wrap()
		;

		if (auto pException = State.f_CheckAbort())
		{
			if (!DownloadResult)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "The download of a cancelled update ended with: {}", DownloadResult.f_GetExceptionStr());

			co_return pException;
		}

		if (!DownloadResult)
			co_return DownloadResult.f_GetException();

		State.m_fOnInfo(fg_Format("Application downloaded, unpacking"));

		co_return fg_Move(*DownloadResult);
	}

	auto CAppManagerActor::fp_UpdateApplication_MakeNewSettings(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState) -> TCFuture<void>
	{
		auto &State = *_pState;
		auto &Application = *State.m_pApplication;

		CApplicationSettings NewSettings = Application.m_Settings;
		EApplicationSetting NewChangedSettings = EApplicationSetting_None;

		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Failed to get settings from version info");
			NewSettings.f_FromVersionInfo(*State.m_pVersionInfo, NewChangedSettings);
		}

		// Keep the configured launch environment during updates. A package can choose an environment during add, when AppManager checks the
		// caller's permission and storage.
		if (NewSettings.m_LaunchEnvironment != Application.m_Settings.m_LaunchEnvironment)
		{
			State.m_fOnInfo("The application stays in its launch environment instead of '{}', which the new version names"_f << NewSettings.m_LaunchEnvironment);
			NewSettings.m_LaunchEnvironment = Application.m_Settings.m_LaunchEnvironment;
		}

#ifdef DPlatformFamily_Windows
		// An update does not reset an existing Windows account password. A generated password survives restart once saved in
		// application settings.
		if (!NewSettings.m_RunAsUser.f_IsEmpty() && NewSettings.m_RunAsUser != Application.m_Settings.m_RunAsUser)
		{
			bool bAccountExists = false;
			{
				auto CaptureScope = co_await (g_CaptureExceptions % "Failed to look up the account of the run-as user");

				CStr UserID;
				bAccountExists = NSys::fg_UserManagement_UserExists(mp_pUniqueUserGroup->f_GetUser(NewSettings.m_RunAsUser), UserID);
			}

			CStrSecure ApplicationPassword;
			for (auto &pOtherApplication : mp_Applications)
			{
				auto &OtherSettings = pOtherApplication->m_Settings;
				if (OtherSettings.m_RunAsUser == NewSettings.m_RunAsUser && !OtherSettings.m_RunAsUserPassword.f_IsEmpty())
				{
					ApplicationPassword = OtherSettings.m_RunAsUserPassword;
					break;
				}
			}

			NewSettings.m_RunAsUserPassword = fg_AppManager_UpdateRunAsUserPassword
				(
					NewSettings.m_RunAsUser
					, bAccountExists
					, State.m_RunAsUserPassword
					, ApplicationPassword
					, mp_GeneratedRunAsPasswords
				)
			;

			if (NewSettings.m_RunAsUserPassword.f_IsEmpty())
			{
				co_return DMibErrorInstance
					(
						"The run-as account '{}' already exists, but AppManager has no password for it. Supply the account password with --run-as-user-password."_f << NewSettings.m_RunAsUser
					)
				;
			}
		}
		else if (!NewSettings.m_RunAsUser.f_IsEmpty() && NewSettings.m_RunAsUserPassword.f_IsEmpty())
			NewSettings.m_RunAsUserPassword = fg_HighEntropyRandomID("23456789ABCDEFGHJKLMNPQRSTWXYZabcdefghijkmnopqrstuvwxyz&=*!@~^") + "2Dg&";
#endif

		CStr Error;
		if (!NewSettings.f_Validate(Error))
			co_return DMibErrorInstance(fg_Format("Updating settings resulted in invalid settings: {}", Error));

		if (CStr AccountError = mp_pEnvironmentManager->f_CheckEnvironmentApplicationAccount(Application.m_Name, NewSettings); !AccountError.f_IsEmpty())
			co_return DMibErrorInstance(fg_Format("Updating settings resulted in invalid settings: {}", AccountError));

		State.m_pNewSettings = fg_Construct(NewSettings);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_DownloadVersion(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		CVersionManager::CVersionInformation VersionInfo;

		if (!State.m_SourcePath.f_IsEmpty())
			VersionInfo = co_await fp_UpdateApplication_ReadPackageVersion(_pState);
		else
			VersionInfo = co_await fp_UpdateApplication_Download(_pState);

		auto &Application = *State.m_pApplication;

		if (Application.m_bDeleted)
			co_return DMibErrorInstance("Application has been deleted, aborting");

		// A mirror can serve the same build with a lower retry sequence than the offer that selected it. Keep the higher sequence when
		// recording a failure.
		if (VersionInfo.m_Time == State.m_VersionTime)
			VersionInfo.m_RetrySequence = fg_Max(VersionInfo.m_RetrySequence, State.m_VersionRetrySequence);

		if (auto *pVersionManagerApplication = mp_VersionManagerApplications.f_FindEqual(Application.m_Settings.m_VersionManagerApplication))
			VersionInfo.m_RetrySequence = fg_Max(VersionInfo.m_RetrySequence, fsp_HighestOfferedRetrySequence(*pVersionManagerApplication, State.m_VersionID, VersionInfo.m_Time));

		if (State.m_VersionID == Application.m_LastTriedInstalledVersion && VersionInfo.m_Time == Application.m_LastTriedInstalledVersionInfo.m_Time)
			VersionInfo.m_RetrySequence = fg_Max(VersionInfo.m_RetrySequence, Application.m_LastTriedInstalledVersionInfo.m_RetrySequence);

		State.m_pVersionInfo = fg_Construct(VersionInfo);

		if (State.m_bDryRun)
			co_return {};

		// A distribution's package settings describe the guest platform. Preserve the host application's settings.
		bool bAgentDistribution = !Application.f_AgentDistributionPlatform().f_IsEmpty();

		if (State.m_bUpdateSettings && !bAgentDistribution)
			co_await fp_UpdateApplication_MakeNewSettings(_pState);

		// Record the downloaded timestamp so completion compares the build actually applied. An explicit version request can fail before
		// that timestamp is available.
		State.m_VersionTime = VersionInfo.m_Time;
		State.m_VersionRetrySequence = VersionInfo.m_RetrySequence;

		if
		(
			Application.m_LastTriedInstalledVersion == Application.m_LastFailedInstalledVersion
			&& Application.m_LastTriedInstalledVersionInfo.m_Time == Application.m_LastFailedInstalledVersionTime
			&& Application.m_LastTriedInstalledVersionInfo.m_RetrySequence == Application.m_LastFailedInstalledVersionRetrySequence
		)
		{
			State.m_FailureHoldError = Application.m_LastTriedInstalledVersionError;
		}

		State.m_bSetLastTried = true;
		Application.m_LastTriedInstalledVersion = State.m_VersionID;
		Application.m_LastTriedInstalledVersionInfo = VersionInfo;
		Application.m_LastTriedInstalledVersionError.f_Clear();

		// The result of a self-update that startup finishes must not replace the result of this attempt, also after this attempt ends.
		if (auto pPending = mp_pPendingSelfUpdate.f_Lock(); pPending && pPending->m_pApplication.f_Get() == &Application)
			pPending->m_bSuperseded = true;

		State.m_fUpdateVersionInfo = [pApplication = State.m_pApplication, VersionID = State.m_VersionID, VersionInfo]
			{
				pApplication->m_LastInstalledVersion = VersionID;
				pApplication->m_LastInstalledVersionInfo = VersionInfo;
			}
		;

		co_await fp_UpdateApplicationJson(State.m_pApplication);
		co_return {};
	}
}
