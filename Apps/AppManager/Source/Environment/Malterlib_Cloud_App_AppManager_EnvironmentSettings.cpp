// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	bool CEnvironmentSettings::f_ParseSettings(CEJsonSorted const &_Params, EEnvironmentSetting &o_ChangedSettings, CStr &o_Error)
	{
		if (auto *pValue = _Params.f_GetMember("Type"))
		{
			auto Type = CAppManagerInterface::fs_EnvironmentTypeFromStr(pValue->f_String());
			if (!Type)
			{
				o_Error = fg_Format("'{}' is not a valid environment type. Valid types are: Local", pValue->f_String());
				return false;
			}

			o_ChangedSettings |= EEnvironmentSetting_Type;
			m_Type = *Type;
		}

		if (auto *pValue = _Params.f_GetMember("AgentApplication"))
		{
			o_ChangedSettings |= EEnvironmentSetting_AgentApplication;
			m_AgentApplication = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("ParentApplication"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ParentApplication;
			m_ParentApplication = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("AutoStart"))
		{
			o_ChangedSettings |= EEnvironmentSetting_AutoStart;
			m_bAutoStart = pValue->f_Boolean();
		}

		if (auto *pValue = _Params.f_GetMember("OSDependencies"))
		{
			o_ChangedSettings |= EEnvironmentSetting_OSDependencies;
			m_OSDependencies.f_Clear();
			for (auto &Package : pValue->f_Array())
				m_OSDependencies.f_Insert(Package.f_String());
		}

		return true;
	}

	void CEnvironmentSettings::f_ApplySettings(EEnvironmentSetting _ChangedSettings, CEnvironmentSettings const &_Source)
	{
		if (_ChangedSettings & EEnvironmentSetting_Type)
			m_Type = _Source.m_Type;
		if (_ChangedSettings & EEnvironmentSetting_AgentApplication)
			m_AgentApplication = _Source.m_AgentApplication;
		if (_ChangedSettings & EEnvironmentSetting_ParentApplication)
			m_ParentApplication = _Source.m_ParentApplication;
		if (_ChangedSettings & EEnvironmentSetting_AutoStart)
			m_bAutoStart = _Source.m_bAutoStart;
		if (_ChangedSettings & EEnvironmentSetting_OSDependencies)
			m_OSDependencies = _Source.m_OSDependencies;
	}

	void CEnvironmentSettings::f_FromInterfaceSettings(CAppManagerInterface::CEnvironmentSettings const &_Settings, EEnvironmentSetting &o_ChangedSettings)
	{
		if (_Settings.m_Type)
		{
			m_Type = *_Settings.m_Type;
			o_ChangedSettings |= EEnvironmentSetting_Type;
		}
		if (_Settings.m_AgentApplication)
		{
			m_AgentApplication = *_Settings.m_AgentApplication;
			o_ChangedSettings |= EEnvironmentSetting_AgentApplication;
		}
		if (_Settings.m_ParentApplication)
		{
			m_ParentApplication = *_Settings.m_ParentApplication;
			o_ChangedSettings |= EEnvironmentSetting_ParentApplication;
		}
		if (_Settings.m_AutoStart)
		{
			m_bAutoStart = *_Settings.m_AutoStart;
			o_ChangedSettings |= EEnvironmentSetting_AutoStart;
		}
		if (_Settings.m_OSDependencies)
		{
			m_OSDependencies = *_Settings.m_OSDependencies;
			o_ChangedSettings |= EEnvironmentSetting_OSDependencies;
		}
	}

	auto CEnvironmentSettings::f_ChangedSettings(CEnvironmentSettings const &_Other) const -> EEnvironmentSetting
	{
		EEnvironmentSetting ChangedSettings = EEnvironmentSetting_None;
		if (m_Type != _Other.m_Type)
			ChangedSettings |= EEnvironmentSetting_Type;
		if (m_AgentApplication != _Other.m_AgentApplication)
			ChangedSettings |= EEnvironmentSetting_AgentApplication;
		if (m_ParentApplication != _Other.m_ParentApplication)
			ChangedSettings |= EEnvironmentSetting_ParentApplication;
		if (m_bAutoStart != _Other.m_bAutoStart)
			ChangedSettings |= EEnvironmentSetting_AutoStart;
		if (m_OSDependencies != _Other.m_OSDependencies)
			ChangedSettings |= EEnvironmentSetting_OSDependencies;

		return ChangedSettings;
	}

	bool CEnvironmentSettings::f_Validate(CStr &o_Error) const
	{
		if (m_Type > CAppManagerInterface::EEnvironmentType_Local)
		{
			o_Error = "Unknown environment type";
			return false;
		}

		return true;
	}

	void CEnvironmentSettings::f_AddPermissionQueries(NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> &o_Permissions, EEnvironmentSetting _ChangedSettings) const
	{
		bool bHostAccess = (_ChangedSettings & EEnvironmentSetting_OSDependencies) && !m_OSDependencies.f_IsEmpty();

		if (bHostAccess)
			o_Permissions["HostAccess"] = {CPermissionQuery{"AppManager/EnvironmentHostAccess"}.f_Description("Give environments access to the host in AppManager")};

		auto fAddApplication = [&](CStr const &_Name, EEnvironmentSetting _Setting, CStr const &_Application)
			{
				if (!(_ChangedSettings & _Setting) || _Application.f_IsEmpty())
					return;

				o_Permissions[_Name] = {CPermissionQuery{"AppManager/AppAll", "AppManager/App/{}"_f << _Application}.f_Description("Access application {} in AppManager"_f << _Application)};
			}
		;

		fAddApplication("AgentApplication", EEnvironmentSetting_AgentApplication, m_AgentApplication);
		fAddApplication("ParentApplication", EEnvironmentSetting_ParentApplication, m_ParentApplication);
	}
}
