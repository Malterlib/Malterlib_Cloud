// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

namespace NMib::NCloud::NAppManager
{
	struct CAppManagerActor::CPackageInstaller
	{
		struct COptions
		{
			CStr m_Source;
			CStr m_Destination;
			CApplicationSettings m_Settings;
			TCSet<CStr> m_AllowExist;        /// Existing content to preserve and exclude from the installed package list.
			TCSharedPointer<CUniqueUserGroup> m_pUniqueUserGroup;
			TCSharedPointer<NAtomic::TCAtomic<bool>> m_pAbort;
			bool m_bForceInstall = false;
			bool m_bMoveSourceFiles = false; /// Move extracted files on the same filesystem to preserve hard links.
			bool m_bEnvironmentManagedStorage = false;
		};

		CPackageInstaller(COptions &&_Options);

		TCVector<CStr> f_Install();

	private:
		void fp_CheckAbort() const;
		TCVector<CFile::CFoundFile> fp_SourceEntries() const;
		CStr fp_DestinationPath(CFile::CFoundFile const &_Found) const;
		static bool fsp_IsInEnvironmentStorage(CStr const &_RelativePath, bool _bDirectory);
		bool fp_IsAllowedToExist(CStr const &_Path) const;
		void fp_MoveFile(CStr const &_Source, CStr const &_Destination) const;
#ifndef DPlatformFamily_Windows
		EFileAttrib fp_InstalledPermissions(CStr const &_Source, CStr const &_Destination) const;
#endif
		bool fp_IsBelowLink(CStr const &_DestinationPath) const;
		CStr fp_DirectoryReplacementError(CStr const &_Path) const;

		void fp_DeleteEntry(CFile::CFoundFile const &_Entry);
		void fp_DeleteTree(CFile::CFoundFile const &_Root);
		void fp_RemoveKeptEntriesFromSource();
		void fp_CheckReplacements();
#ifndef DPlatformFamily_Windows
		void fp_SetKeptDirectoryModes();
#endif
		void fp_MoveReplacedFiles();
		void fp_CopyPackage();
		CFile::EDiffCopyChangeAction fp_OnCopyChange(CFile::EDiffCopyChange _Change, CStr const &_Source, CStr const &_Destination);
		void fp_CheckExecutable();
		TCVector<CStr> fp_FinishFiles();

		COptions mp_Options;
#ifndef DPlatformFamily_Windows
		TCMap<CStr, CStr> mp_CopiedFiles;
#endif
	};
}
