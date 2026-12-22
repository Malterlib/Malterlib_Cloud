// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Concurrency/DistributedApp>
#include <Mib/Cloud/AppManager>

namespace NMib::NCloud
{
	NConcurrency::TCActor<NConcurrency::CDistributedAppActor> fg_ConstructApp_AppManager();

	auto fg_AppManager_UpdateRunAsUserPassword
		(
			NStr::CStr const &_RunAsUser
			, bool _bAccountExists
			, NStr::CStrSecure const &_SuppliedPassword
			, NStr::CStrSecure const &_ApplicationPassword
			, NContainer::TCMap<NStr::CStr, NStr::CStrSecure> &o_GeneratedPasswords
		)
		-> NStr::CStrSecure
	;

	auto fg_AppManager_RegisterInProcessFactory
		(
			NStr::CStr const &_ExecutablePath
			, NFunction::TCFunction<NConcurrency::TCActor<NConcurrency::CDistributedAppActor> ()> &&_fDistributedAppFactory
		)
		-> COnScopeExitShared
	;

	NStr::CStr fg_AppManager_SanitizeGuestText(NStr::CStr const &_Text, umint _MaxLength);
	NStr::CStr fg_AppManager_SanitizeGuestError(NStr::CStr const &_Error, umint _MaxLength);

	struct CAppManagerOSIdentity
	{
		NStr::CStr m_ID;                         /// Lowercase os-release ID on Linux, with "linux" as a fallback. Other IDs are "macos" and "windows".
		NContainer::TCVector<NStr::CStr> m_Like; /// Lowercase os-release ID_LIKE entries on Linux.
	};

	CAppManagerOSIdentity fg_AppManager_ParseOSRelease(NStr::CStr const &_Contents);
	CAppManagerOSIdentity fg_AppManager_GetOSIdentity();

	struct CAppManagerOSDependencyInstallScript
	{
		NContainer::TCVector<NStr::CStr> f_ShellArguments() const;

		NStr::CStr m_Script;                         /// The /bin/sh script of the package manager. Empty without packages for the operating system, or when they can't be installed.
		NContainer::TCVector<NStr::CStr> m_Packages; /// The arguments of the script.
	};

	auto fg_AppManager_GetOSDependencyInstallScript
		(
			CAppManagerOSIdentity const &_Identity
			, NContainer::TCMap<NStr::CStr, NContainer::TCVector<NStr::CStr>> const &_Dependencies
			, NStr::CStr &o_Error
		)
		-> CAppManagerOSDependencyInstallScript
	;

	bool fg_AppManager_HasLinkedParent(NStr::CStr const &_Directory, NStr::CStr const &_File);
	bool fg_AppManager_IsInPrivateDirectory(NStr::CStr const &_File);
	void fg_AppManager_DeleteApplicationFile(NStr::CStr const &_Directory, NStr::CStr const &_File);
	void fg_AppManager_CreateApplicationDirectory(NStr::CStr const &_Directory, NStr::CStr const &_RelativeDirectory);
	void fg_AppManager_SetApplicationDirectoryOwners
		(
			NStr::CStr const &_LinkDirectory
			, NStr::CStr const &_Directory
			, NContainer::TCSet<NStr::CStr> const &_RelativeDirectories
			, NStr::CStr const &_User
			, NStr::CStr const &_Group
			, NAtomic::TCAtomic<bool> const *_pAbort = nullptr
		)
	;
	bool fg_AppManager_ApplicationFileNeedsOwners(NStr::CStr const &_Path, NStr::CStr const &_User, NStr::CStr const &_Group);
	NStr::CStr fg_AppManager_LowPortExecutablePath(NStr::CStr const &_Directory, NStr::CStr const &_Executable);
#ifdef DPlatformFamily_Linux
	NStr::CStr fg_AppManager_LowPortExecutableDigest(NStr::CStr const &_Path);
	NStr::CStr fg_AppManager_InstalledLowPortExecutablePath(NStr::CStr const &_Directory, NStr::CStr const &_Executable, NStr::CStr const &_InstalledDigest);
#endif
	auto fg_AppManager_ReplaceApplicationFiles
		(
			NStr::CStr const &_Directory
			, NStr::CStr const &_SourceDirectory
			, NContainer::TCVector<NStr::CStr> const &_OldFiles
			, NContainer::TCVector<NStr::CStr> const &_Files
			, NAtomic::TCAtomic<bool> const *_pAbort = nullptr
		)
		-> NContainer::TCVector<NStr::CStr>
	;
}
