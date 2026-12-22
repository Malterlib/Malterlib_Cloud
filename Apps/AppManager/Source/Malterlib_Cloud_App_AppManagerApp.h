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

	bool fg_AppManager_HasLinkedParent(NStr::CStr const &_Directory, NStr::CStr const &_File);
	bool fg_AppManager_IsInPrivateDirectory(NStr::CStr const &_File);
	void fg_AppManager_DeleteApplicationFile(NStr::CStr const &_Directory, NStr::CStr const &_File);
	void fg_AppManager_CreateApplicationDirectory(NStr::CStr const &_Directory, NStr::CStr const &_RelativeDirectory);
	auto fg_AppManager_ReplaceApplicationFiles
		(
			NStr::CStr const &_Directory
			, NStr::CStr const &_SourceDirectory
			, NContainer::TCVector<NStr::CStr> const &_OldFiles
			, NContainer::TCVector<NStr::CStr> const &_Files
		)
		-> NContainer::TCVector<NStr::CStr>
	;
}
