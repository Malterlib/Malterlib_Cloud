// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Cryptography/RandomID>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::fp_UpdateApplication_Download(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState) -> TCFuture<CVersionManager::CVersionInformation>
	{
		auto &State = *_pState;

		State.m_fOnInfo(fg_Format("Downloading version '{}' from version managers", State.m_VersionID));

		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_DownloadVersion, {});

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		CStr DownloadDirectoryRoot = State.m_pApplication->f_GetDirectory() / "TempVersionDownload";
		CStr DownloadDirectory = DownloadDirectoryRoot / fg_FastRandomID();
		State.m_SourcePath = DownloadDirectory;
		State.m_AllowSourceExist[DownloadDirectoryRoot];

		State.m_DownloadDirectoryCleanup = g_BlockingActorSubscription / [DownloadDirectoryRoot]
			{
				try
				{
					if (CFile::fs_FileExists(DownloadDirectoryRoot))
						CFile::fs_DeleteDirectoryRecursive(DownloadDirectoryRoot);
				}
				catch (CExceptionFile const &_Exception)
				{
					[[maybe_unused]] auto &Exception = _Exception;
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to clean up version download: {}", Exception);
				}
			}
		;

		auto VersionInfo = co_await fp_DownloadApplication(State.m_pApplication->m_Settings.m_VersionManagerApplication, State.m_VersionID, DownloadDirectory);

		State.m_fOnInfo(fg_Format("Application downloaded, unpacking"));

		co_return fg_Move(VersionInfo);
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

		CStr Error;
		if (!NewSettings.f_Validate(Error))
			co_return DMibErrorInstance(fg_Format("Updating settings resulted in invalid settings: {}", Error));

		State.m_pNewSettings = fg_Construct(NewSettings);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_DownloadVersion(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		if (!State.m_SourcePath.f_IsEmpty())
			co_return {}; // Already specified

		CVersionManager::CVersionInformation VersionInfo = co_await fp_UpdateApplication_Download(_pState);

		auto &Application = *State.m_pApplication;

		if (Application.m_bDeleted)
			co_return DMibErrorInstance("Application has been deleted, aborting");

		State.m_pVersionInfo = fg_Construct(VersionInfo);

		if (State.m_bDryRun)
			co_return {};

		if (State.m_bUpdateSettings)
			co_await fp_UpdateApplication_MakeNewSettings(_pState);

		State.m_bSetLastTried = true;
		Application.m_LastTriedInstalledVersion = State.m_VersionID;
		Application.m_LastTriedInstalledVersionInfo = VersionInfo;
		Application.m_LastTriedInstalledVersionError.f_Clear();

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
