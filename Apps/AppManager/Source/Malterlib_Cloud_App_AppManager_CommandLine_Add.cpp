// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<uint32> CAppManagerActor::fp_CommandLine_AddApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto CallingHostInfo = fg_GetCallingHostInfo();
		CStr Name = _Params["Name"].f_String();
		bool bForceOverwrite = _Params["ForceOverwrite"].f_Boolean();
		bool bForceInstall = _Params["ForceInstall"].f_Boolean();

		EApplicationSetting ChangedSettings = EApplicationSetting_None;
		CApplicationSettings Settings;
		{
			CStr Error;
			if (!Settings.f_ParseSettings(_Params, ChangedSettings, Error, true))
				co_return DMibErrorInstance(Error);
		}

		CStr Version;
		if (auto *pValue = _Params.f_GetMember("Version"))
			Version = pValue->f_String();

		bool bNullPackage = _Params["Package"].f_Type() == EJsonType_Null;

		CStr Package;
		if (!bNullPackage)
			Package = _Params["Package"].f_String();

		if (Package.f_IsEmpty() && !bNullPackage)
			co_return DMibErrorInstance("You have to specify a package");

		bool bFromFile = _Params["FromFile"].f_Boolean();

		if (bFromFile && bNullPackage)
			co_return DMibErrorInstance("You cannot specify from file when installing will null package");

		if (Name.f_IsEmpty())
		{
			if (bFromFile || bNullPackage)
				co_return DMibErrorInstance("You have to specify application name");
			else
				Name = Package;
		}

		bool bSettingsFromVersionInfo = _Params["SettingsFromVersionInfo"].f_Boolean();

		CStr Platform;
		TCOptional<CVersionManager::CVersionIDAndPlatform> VersionID;

		if (!bFromFile && !bNullPackage)
		{
			CVersionManager::CVersionIDAndPlatform VersionIDTemp;
			if (auto *pValue = _Params.f_GetMember("VersionManagerPlatform"))
			{
				VersionIDTemp.m_Platform = pValue->f_String();
				VersionID = VersionIDTemp;
			}
			if (!Version.f_IsEmpty())
			{
				CStr Error;
				if (!CVersionManager::fs_IsValidVersionIdentifier(Version, Error, &VersionIDTemp.m_VersionID))
					co_return DMibErrorInstance(fg_Format("Invalid version format: {}", Error));
				VersionID = VersionIDTemp;
			}
			Settings.m_VersionManagerApplication = Package;
		}
		else if (!bNullPackage)
			Package = CFile::fs_GetExpandedPath(CFile::fs_GetFullPath(Package, mp_State.m_RootDirectory));

		CAddApplicationParams Params;
		Params.m_Name = Name;
		Params.m_Settings = Settings;
		Params.m_ChangedSettings = ChangedSettings;
		Params.m_FromLocalFile = bFromFile ? Package : CStr();
		Params.m_Version = VersionID;
		Params.m_CallingHostInfo = CallingHostInfo;
		Params.m_bForceOverwriteEncryption = bForceOverwrite;
		Params.m_bForceInstall = bForceInstall;
		Params.m_bSettingsFromVersionInfo = bSettingsFromVersionInfo;
		Params.m_fOnInfo = [_pCommandLine](CStr const &_Info)
			{
				*_pCommandLine += _Info + DMibNewLine;
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Add: {}", _Info);
			}
		;

		auto Result = co_await fp_AddApplication(fg_Move(Params)).f_Wrap();

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}
}
