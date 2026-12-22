// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<TCVector<CStr>> CAppManagerActor::fp_AddApplication_InstallOnHost(TCSharedPointer<CAddApplicationState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto pApplication = State.m_pApplication;

		auto BlockingActorCheckout = fg_BlockingActor();
		auto Files = co_await
			(
				g_Dispatch(BlockingActorCheckout) /
				[
					pApplication
					, Directory = pApplication->f_GetDirectory()
					, SourcePath = State.m_SourcePath
					, DownloadDirectoryRoot = State.m_pDownloadDirectory->f_IsEmpty() ? CStr() : CStr(CFile::fs_GetPath(*State.m_pDownloadDirectory))
					, fOnInfo = State.m_Params.m_fOnInfo
					, bForceInstall = State.m_Params.m_bForceInstall
					, bNullPackage = State.m_bNullApplication
					, pUniqueUserGroup = mp_pUniqueUserGroup
					, RootDirectory = mp_State.m_RootDirectory
					, pAbort = mp_pAbortFileReplacements
				]
				() mutable -> TCVector<CStr>
				{
					fsp_CreateApplicationUserGroup(pApplication->m_Settings, fOnInfo, Directory / ".home", pUniqueUserGroup);

					TCVector<CStr> Files;

					if (!bNullPackage)
					{
						if (CFile::fs_FileExists(SourcePath, EFileAttrib_Directory))
						{
							auto Files = CFile::fs_FindFiles(SourcePath + "/*");
							if (Files.f_GetLen() == 1 && (Files[0].f_EndsWith(".tar.gz") || Files[0].f_EndsWith(".tar.zst") || Files[0].f_EndsWith(".tar")))
								SourcePath = Files[0];
						}
						TCSet<CStr> AllowExist;
						AllowExist[Directory + "/lost+found"];
						AllowExist[Directory + "/.home"];
						AllowExist[Directory + "/.tmp"];
						if (!DownloadDirectoryRoot.f_IsEmpty())
							AllowExist[DownloadDirectoryRoot];
						CStr Output = fsp_UnpackApplication
							(
								RootDirectory
								, SourcePath
								, Directory
								, pApplication->m_Name
								, pApplication->m_Settings
								, Files
								, AllowExist
								, bForceInstall
								, pUniqueUserGroup
							)
						;
						if (!Output.f_IsEmpty())
							fOnInfo(Output.f_TrimRight());
					}

					fsp_UpdateApplicationFilePermissions
						(
							Directory
							, pApplication
							, pApplication->m_Settings
							, pApplication->m_LastInstalledVersionInfo
							, pApplication->m_Files
							, pUniqueUserGroup
							, fOnInfo
							, EApplicationSetting_RunAsUser | EApplicationSetting_RunAsGroup
							, pAbort.f_Get()
						)
					;

					return Files;
				}
				% "Failed to unpack application" % Auditor
			)
		;

		co_return fg_Move(Files);
	}
}
