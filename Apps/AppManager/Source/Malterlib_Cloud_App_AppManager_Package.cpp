// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	// Check the distributed app's stopping flag here because the process launcher can receive its shutdown request later.
	auto CAppManagerActor::fp_LaunchSimpleEndedAtShutdown(CProcessLaunchActor::CSimpleLaunch _Launch) -> TCFuture<CProcessLaunchActor::CSimpleLaunchResult>
	{
		if (mp_State.m_bStoppingApp || mp_Shutdown.f_RefusesLaunches())
			co_return DMibErrorInstance("The AppManager is shutting down");

		co_return co_await mp_Shutdown.f_Launcher()(&CProcessLauncherActor::f_LaunchEndedAtShutdown, fg_Move(_Launch));
	}

	// A forced removal of the application ends the program, as does shutdown
	auto CAppManagerActor::fp_LaunchForApplication(CProcessLaunchActor::CSimpleLaunch _Launch, TCSharedPointer<CApplication> _pApplication)
		-> TCFuture<CProcessLaunchActor::CSimpleLaunchResult>
	{
		if (mp_State.m_bStoppingApp || mp_Shutdown.f_RefusesLaunches())
			co_return DMibErrorInstance("The AppManager is shutting down");

		if (_pApplication && (_pApplication->f_IsRemoving() || fp_UpdateLostParent(*_pApplication)))
			co_return DMibErrorInstance("The application is being removed");

		CStr LaunchID = fg_RandomID();
		uint64 iProcess = ++mp_iRunningUpdateProcess;
		if (_pApplication)
		{
			auto &RunningProcess = mp_RunningUpdateProcesses[iProcess];
			RunningProcess.m_pApplication = _pApplication;
			RunningProcess.m_fAbort = [this, LaunchID]() -> TCFuture<void>
				{
					return mp_Shutdown.f_Launcher()(&CProcessLauncherActor::f_CancelLaunch, LaunchID);
				}
			;
		}
		auto RemoveProcess = g_OnScopeExit / [this, iProcess]
			{
				mp_RunningUpdateProcesses.f_Remove(iProcess);
			}
		;

		co_return co_await mp_Shutdown.f_Launcher()(&CProcessLauncherActor::f_LaunchCancelable, fg_Move(_Launch), LaunchID);
	}

	CStr CAppManagerActor::fsp_FindPackageArchive(CStr const &_Source)
	{
		if (!CFile::fs_FileExists(_Source, EFileAttrib_Directory))
			return _Source;

		auto Files = CFile::fs_FindFiles(_Source + "/*");
		if (Files.f_GetLen() != 1 || !(Files[0].f_EndsWith(".tar.gz") || Files[0].f_EndsWith(".tar.zst") || Files[0].f_EndsWith(".tar")))
			return {};

		return Files[0];
	}

	// An empty result tells the caller to use the extracted destination. The caller owns cleanup if extraction stops partway.
	auto CAppManagerActor::fp_PreparePackageSource
		(
			CStr _Source
			, CStr _ArchiveDestination
			, CStr _ApplicationName
			, TCFunction<void (CStr const &_Info)> _fOnInfo
			, TCSharedPointer<CApplication> _pUpdatedApplication
		)
		-> TCFuture<CStr>
	{
		CStr Archive;
		{
			auto BlockingActorCheckout = fg_BlockingActor();
			Archive = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [_Source, _ArchiveDestination]() -> CStr
					{
						CStr Archive = fsp_FindPackageArchive(_Source);
						if (!Archive.f_IsEmpty())
							CFile::fs_CreateDirectory(_ArchiveDestination);

						return Archive;
					}
				)
			;
		}

		if (Archive.f_IsEmpty())
			co_return _Source;

		CProcessLaunchActor::CSimpleLaunch Launch
			(
				mp_State.m_RootDirectory / "bin/bsdtar"
				, fg_CreateVector<CStr>("--no-same-owner", "--no-xattr", "-xf", Archive)
				, _ArchiveDestination
				, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
			)
		;
		Launch.m_Params.m_bMergeEnvironment = true;
		Launch.m_LogName = "Application/{}/Extract"_f << _ApplicationName;

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "[{}] Extracting application", _ApplicationName);

		auto Result = co_await fp_LaunchForApplication(fg_Move(Launch), _pUpdatedApplication).f_Wrap();
		if (!Result)
			co_return DMibErrorInstance("[{}] Failed to extract application package. {}"_f << _ApplicationName << Result.f_GetExceptionStr());

		if (CStr Output = Result->f_GetCombinedOut().f_Trim(); !Output.f_IsEmpty())
			_fOnInfo(Output);

		co_return {};
	}

	auto CAppManagerActor::fp_ReadPackageVersionInfo(CStr _Package, TCSet<CStr> _UpdateTags, TCSharedPointer<CApplication> _pUpdatedApplication) -> TCFuture<CPackageVersionInfo>
	{
		// A directory can have an archive suffix. Use the same archive lookup when reading metadata and extracting files.
		CStr Package;
		bool bArchive = false;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			CStr Archive = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [_Package]
					{
						return fsp_FindPackageArchive(_Package);
					}
				)
			;

			Package = Archive.f_IsEmpty() ? _Package : Archive;
			bArchive = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [Archive]
					{
						return !Archive.f_IsEmpty() && CFile::fs_FileExists(Archive, EFileAttrib_File);
					}
				)
			;
		}

		CPackageMetadata Metadata;
		if (bArchive)
			Metadata = co_await fp_ReadArchiveMetadata(Package, _pUpdatedApplication);
		else
		{
			auto BlockingActorCheckout = fg_BlockingActor();
			Metadata = co_await
				(
					(
						g_Dispatch(BlockingActorCheckout) / [Package]
						{
							return fsp_ReadDirectoryMetadata(Package);
						}
					)
					% "Failed to read version info from package"
				)
			;
		}

		CPackageVersionInfo PackageInfo;
		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Invalid package version metadata");
			PackageInfo = fsp_ParsePackageMetadata(Metadata);
		}

		fp_ApplyOfferedVersionInfo(PackageInfo, _UpdateTags);

		co_return fg_Move(PackageInfo);
	}

	auto CAppManagerActor::fp_ReadArchiveMetadata(CStr _Package, TCSharedPointer<CApplication> _pUpdatedApplication) -> TCFuture<CPackageMetadata>
	{
		// Use the first matching metadata entry to agree with version uploads. Run both archive reads through the launcher so shutdown and a
		// forced removal can end them.
		auto fReadArchive = [&](TCVector<CStr> &&_Arguments) -> TCFuture<CProcessLaunchActor::CSimpleLaunchResult>
			{
				CProcessLaunchActor::CSimpleLaunch Launch
					{
						mp_State.m_RootDirectory / "bin/bsdtar"
						, fg_Move(_Arguments)
						, CFile::fs_GetPath(_Package)
						, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
					}
				;

				return fp_LaunchForApplication(fg_Move(Launch), _pUpdatedApplication);
			}
		;

		auto [LaunchResult, ListResult] = co_await
			(
				(fReadArchive({"-xqOf", _Package, "*VersionInfo.json"}) % "Failed to extract VersionInfo.json from the package")
				+ (fReadArchive({"-tvvf", _Package}) % "Failed to list the files of the package")
			)
		;

		// Use the newest entry in the archive listing so copying the archive does not reset the version time.
		CTime VersionTime = CVersionManagerHelper::fs_GetNewestFileTime(ListResult.f_GetStdOut());

		CStr Contents = LaunchResult.f_GetStdOut();
		if (Contents.f_StartsWith("\xEF\xBB\xBF"))
			Contents = Contents.f_Extract(3);

		co_return CPackageMetadata{.m_VersionInfo = fg_Move(Contents), .m_Time = VersionTime};
	}

	auto CAppManagerActor::fsp_ReadDirectoryMetadata(CStr const &_Package) -> CPackageMetadata
	{
		if (!CFile::fs_FileExists(_Package, EFileAttrib_Directory))
			DMibError("The package '{}' is neither a directory nor an archive"_f << _Package);

		CStr VersionInfoFile;

		if (CFile::fs_FileExists(_Package / "VersionInfo.json", EFileAttrib_File))
			VersionInfoFile = _Package / "VersionInfo.json";
		else
		{
			auto Files = CFile::fs_FindFiles(_Package / "*VersionInfo.json", EFileAttrib_File, false);

			if (Files.f_IsEmpty())
				DMibError("The package '{}' has no VersionInfo.json"_f << _Package);
			if (Files.f_GetLen() != 1)
				DMibError("The package '{}' has more than one *VersionInfo.json"_f << _Package);

			VersionInfoFile = Files[0];
		}

		// Use millisecond precision to match the time VersionManager records on upload.
		CFile::CFindFilesOptions FindOptions{_Package + "/*", true};
		FindOptions.m_AttribMask = EFileAttrib_File;
		CTime Newest;
		for (auto &FoundFile : CFile::fs_FindFiles(FindOptions))
		{
			// Use the link's timestamp if reading its target's timestamp fails, including for a dangling link.
			CTime FoundTime;
			if (FoundFile.m_Attribs & EFileAttrib_Link)
			{
				try
				{
					FoundTime = CFile::fs_GetWriteTime(FoundFile.m_Path);
				}
				catch (CExceptionFile const &)
				{
					FoundTime = CFile::fs_GetWriteTimeOnLink(FoundFile.m_Path);
				}
			}
			else
				FoundTime = CFile::fs_GetWriteTime(FoundFile.m_Path);

			if (!Newest.f_IsValid() || FoundTime > Newest)
				Newest = FoundTime;
		}

		CTime VersionTime = CTimeConvert::fs_FromUnixMilliseconds(CTimeConvert(Newest).f_UnixMilliseconds());
		return {.m_VersionInfo = CFile::fs_ReadStringFromFile(VersionInfoFile, true), .m_Time = VersionTime};
	}

	auto CAppManagerActor::fsp_ParsePackageMetadata(CPackageMetadata const &_Metadata) -> CPackageVersionInfo
	{
		CPackageVersionInfo PackageInfo;

		CEJsonSorted VersionInfoJson = CEJsonSorted::fs_FromString(_Metadata.m_VersionInfo);

		CStr Application;
		CStr Version;
		CStr Configuration;
		CStr Platform;
		CEJsonSorted ExtraInfo;

		if (auto *pValue = VersionInfoJson.f_GetMember("Application", EJsonType_String))
			Application = pValue->f_String();
		if (auto *pValue = VersionInfoJson.f_GetMember("Version", EJsonType_String))
			Version = pValue->f_String();
		if (auto *pValue = VersionInfoJson.f_GetMember("Configuration", EJsonType_String))
			Configuration = pValue->f_String();
		if (auto *pValue = VersionInfoJson.f_GetMember("Platform", EJsonType_String))
			Platform = pValue->f_String();
		if (auto *pValue = VersionInfoJson.f_GetMember("ExtraInfo", EJsonType_Object))
			ExtraInfo = pValue->f_Object();

		if (Application.f_IsEmpty())
			DMibError("Application must be specified");
		if (Version.f_IsEmpty())
			DMibError("Version must be specified");

		if (!CVersionManager::fs_IsValidApplicationName(Application))
			DMibError("Application format is invalid");

		{
			CStr Error;
			if (!CVersionManager::fs_IsValidVersionIdentifier(Version, Error, &PackageInfo.m_VersionID.m_VersionID))
				DMibError(fg_Format("Version identifier format is invalid: {}", Error));
		}

		if (!CVersionManager::fs_IsValidPlatform(Platform))
			DMibError("Invalid version platform format");

		PackageInfo.m_VersionID.m_Platform = Platform;
		PackageInfo.m_VersionInfo.m_Configuration = Configuration;
		PackageInfo.m_VersionInfo.m_ExtraInfo = fg_Move(ExtraInfo);
		PackageInfo.m_VersionInfo.m_Time = _Metadata.m_Time;
		PackageInfo.m_Application = fg_Move(Application);

		return PackageInfo;
	}

	// Match cached offers by metadata because the lookup does not compare the contents of different builds.
	void CAppManagerActor::fp_ApplyOfferedVersionInfo(CPackageVersionInfo &o_PackageInfo, TCSet<CStr> const &_UpdateTags) const
	{
		if (auto *pVersionManagerApplication = mp_VersionManagerApplications.f_FindEqual(o_PackageInfo.m_Application))
		{
			CVersionManagerVersion::CCompareApplicationByTime CompareByTime;
			CVersionManagerVersion const *pOffered = nullptr;
			bool bOfferedHasTags = false;

			auto fCompareLowerBound = []<typename tf_CRight>(CVersionManagerVersion const &_Version, tf_CRight const &_Right) -> COrdering_Partial
				{
					if constexpr (NTraits::cIsSame<tf_CRight, CVersionManagerVersion>)
						return CVersionManagerVersion::CCompareApplication()(_Version, _Right);
					else
					{
						COrdering_Partial Result = _Version.f_GetVersionID() <=> _Right;
						if (Result == 0)
							return COrdering_Partial::greater;

						return Result;
					}
				}
			;

			decltype(pVersionManagerApplication->m_Versions)::CIteratorConst iVersion;
			iVersion.f_InitForSearch(pVersionManagerApplication->m_Versions);
			for
			(
				iVersion.f_FindSmallestGreaterThanEqualForward(o_PackageInfo.m_VersionID, fCompareLowerBound)
				; iVersion && iVersion->f_GetVersionID() == o_PackageInfo.m_VersionID
				; ++iVersion
			)
			{
				auto &RemoteVersion = *iVersion;

				bool bHasTags = true;
				for (auto &Tag : _UpdateTags)
				{
					if (!RemoteVersion.m_VersionInfo.m_Tags.f_FindEqual(Tag))
					{
						bHasTags = false;
						break;
					}
				}

				if (!pOffered || (bHasTags && !bOfferedHasTags) || (bHasTags == bOfferedHasTags && CompareByTime(RemoteVersion, *pOffered) > 0))
				{
					pOffered = &RemoteVersion;
					bOfferedHasTags = bHasTags;
				}
			}

			if (pOffered)
			{
				o_PackageInfo.m_VersionInfo.m_Time = pOffered->m_VersionInfo.m_Time;
				o_PackageInfo.m_VersionInfo.m_Tags = pOffered->m_VersionInfo.m_Tags;
				o_PackageInfo.m_VersionInfo.m_RetrySequence = fsp_HighestOfferedRetrySequence(*pVersionManagerApplication, o_PackageInfo.m_VersionID, pOffered->m_VersionInfo.m_Time);
				o_PackageInfo.m_VersionInfo.m_nFiles = pOffered->m_VersionInfo.m_nFiles;
				o_PackageInfo.m_VersionInfo.m_nBytes = pOffered->m_VersionInfo.m_nBytes;
			}
		}
	}

	// Use the highest retry sequence offered for this build. A retry can reach one VersionManager before its mirrors.
	auto CAppManagerActor::fsp_HighestOfferedRetrySequence(CVersionManagerApplication const &_Application, CVersionManager::CVersionIDAndPlatform const &_VersionID, CTime const &_Time)
		-> uint32
	{
		uint32 RetrySequence = 0;
		for (auto &Version : _Application.m_Versions)
		{
			if (Version.f_GetVersionID() == _VersionID && Version.m_VersionInfo.m_Time == _Time)
				RetrySequence = fg_Max(RetrySequence, Version.m_VersionInfo.m_RetrySequence);
		}

		return RetrySequence;
	}
}
