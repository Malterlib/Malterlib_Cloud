// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

#ifndef DPlatformFamily_Windows
#	include <Mib/Core/PlatformSpecific/PosixErrNo>
#	include <dirent.h>
#	include <grp.h>
#	include <pwd.h>
#	include <sys/stat.h>
#	include <unistd.h>
#endif

namespace NMib::NCloud::NAppManager
{
#ifndef DPlatformFamily_Windows
	namespace
	{
		// The application files stay when the container or system image is replaced, but the accounts can have other numbers there, and a number can
		// belong to the account of another application. This table beside the files has every account that the agent created for an application.
		constexpr ch8 const *gc_pAccountTableFile = "ApplicationAccounts.json";

		CEJsonSorted fg_ReadAccountTable(CStr const &_File)
		{
			struct stat Info;
			if (lstat(_File.f_GetStr(), &Info) != 0)
			{
				if (errno == ENOENT)
					return CEJsonSorted(EJsonType_Object);

				DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("lstat('{}') when reading the accounts") << _File, errno));
			}

			return CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(_File, true), _File);
		}

		void fg_WriteAccountTable(CStr const &_File, CEJsonSorted const &_Table)
		{
			CStr NewFile = _File + ".new";
			CFile::fs_WriteStringToFile(NewFile, _Table.f_ToString(), false, EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UnixAttributesValid);
			CFile::fs_AtomicReplaceFile(NewFile, _File);
		}

		// Numbers without an account, for files whose account could not be created and while owners are changed. New accounts get lower numbers, and
		// rootless Docker has no numbers above 65536.
		constexpr int64 gc_FirstReservedID = 60100;
		constexpr int64 gc_LastReservedID = 64999;

		struct CGuestUser
		{
			CStr m_Group;
			CStr m_Home;
			bool m_bHasShell = false;
		};

		// Blocking actors run at the same time, so use the functions that don't share a result.
		template <typename tf_CEntry, typename tf_FGet>
		bool fg_GetAccountEntry(tf_CEntry &o_Entry, CByteVector &o_Buffer, tf_FGet &&_fGet)
		{
			o_Buffer.f_SetLen(16 * 1024);
			for (;;)
			{
				tf_CEntry *pResult = nullptr;
				int Error = _fGet(&o_Entry, reinterpret_cast<char *>(o_Buffer.f_GetArray()), size_t(o_Buffer.f_GetLen()), &pResult);
				if (!Error)
					return pResult != nullptr;

				// Some systems report an account that does not exist as one of these errors
				if (Error == ENOENT || Error == ESRCH)
					return false;

				if (Error != ERANGE || o_Buffer.f_GetLen() >= 16 * 1024 * 1024)
					DMibError(NMib::NPlatform::fg_FormatErrno("Failed to look up an account", Error));

				o_Buffer.f_SetLen(o_Buffer.f_GetLen() * 2);
			}
		}

		bool fg_IsAccountID(bool _bUser, int64 _ID)
		{
			CByteVector Buffer;
			if (_bUser)
			{
				struct passwd Entry;
				return fg_GetAccountEntry
					(
						Entry
						, Buffer
						, [&](auto *_pEntry, char *_pBuffer, size_t _Len, auto **_pResult)
						{
							return getpwuid_r(uid_t(_ID), _pEntry, _pBuffer, _Len, _pResult);
						}
					)
				;
			}

			struct group Entry;
			return fg_GetAccountEntry
				(
					Entry
					, Buffer
					, [&](auto *_pEntry, char *_pBuffer, size_t _Len, auto **_pResult)
					{
						return getgrgid_r(gid_t(_ID), _pEntry, _pBuffer, _Len, _pResult);
					}
				)
			;
		}

		// The image can have the account already, with other settings than those of the application.
		CGuestUser fg_GetGuestUser(CStr const &_Name)
		{
			CByteVector Buffer;
			struct passwd Entry;
			bool bFound = fg_GetAccountEntry
				(
					Entry
					, Buffer
					, [&](auto *_pEntry, char *_pBuffer, size_t _Len, auto **_pResult)
					{
						return getpwnam_r(_Name.f_GetStr(), _pEntry, _pBuffer, _Len, _pResult);
					}
				)
			;
			if (!bFound)
				DMibError(fg_Format("The account '{}' was not found", _Name));

			CGuestUser User;
			User.m_Home = CStr(Entry.pw_dir);
			CStr Shell(Entry.pw_shell);
			User.m_bHasShell = !Shell.f_IsEmpty() && !Shell.f_EndsWith("/nologin") && !Shell.f_EndsWith("/false");

			CByteVector GroupBuffer;
			struct group Group;
			bool bFoundGroup = fg_GetAccountEntry
				(
					Group
					, GroupBuffer
					, [&](auto *_pEntry, char *_pBuffer, size_t _Len, auto **_pResult)
					{
						return getgrgid_r(Entry.pw_gid, _pEntry, _pBuffer, _Len, _pResult);
					}
				)
			;
			if (bFoundGroup)
				User.m_Group = CStr(Group.gr_name);

			return User;
		}

		int64 fg_AccountID(CStr const &_ID)
		{
			return int64(uint32(_ID.f_ToInt(int64(-1))));
		}

		// CFile::fs_FindFiles leaves out directories that it fails to read, which would leave files with the number of another account.
		void fg_ForEachEntry(CStr const &_Directory, TCFunction<void (CStr const &_Path, struct stat const &_Info)> const &_fOnEntry)
		{
			struct stat RootInfo;
			if (lstat(_Directory.f_GetStr(), &RootInfo) != 0)
			{
				if (errno == ENOENT)
					return;

				DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("lstat('{}') when restoring file owners") << _Directory, errno));
			}

			if (!S_ISDIR(RootInfo.st_mode))
				DMibError(fg_Format("'{}' is not a directory", _Directory));

			TCVector<CStr> Directories;
			Directories.f_Insert(_Directory);
			while (!Directories.f_IsEmpty())
			{
				CStr Directory = Directories.f_PopBack();
				DIR *pDirectory = opendir(Directory.f_GetStr());

				// The data of an application can be deleted at the same time
				if (!pDirectory && errno == ENOENT)
					continue;

				if (!pDirectory)
					DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("opendir('{}') when restoring file owners") << Directory, errno));

				auto Close = g_OnScopeExit / [&]
					{
						closedir(pDirectory);
					}
				;

				for (;;)
				{
					errno = 0;
					struct dirent *pEntry = readdir(pDirectory);
					if (!pEntry)
					{
						if (errno)
							DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("readdir('{}') when restoring file owners") << Directory, errno));
						break;
					}

					CStr Name(pEntry->d_name);
					if (Name == "." || Name == "..")
						continue;

					CStr Path = Directory + "/" + Name;
					struct stat Info;
					if (lstat(Path.f_GetStr(), &Info) != 0)
					{
						if (errno == ENOENT)
							continue;

						DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("lstat('{}') when restoring file owners") << Path, errno));
					}

					_fOnEntry(Path, Info);

					if (S_ISDIR(Info.st_mode))
						Directories.f_Insert(fg_Move(Path));
				}
			}
		}

		// Returns a reserved number that neither an account nor a file uses, and marks it as used.
		int64 fg_TakeReservedID(bool _bUser, TCSet<int64> &o_UsedIDs)
		{
			for (int64 ID = gc_FirstReservedID; ID <= gc_LastReservedID; ++ID)
			{
				if (o_UsedIDs.f_FindEqual(ID) || fg_IsAccountID(_bUser, ID))
					continue;

				o_UsedIDs[ID];
				return ID;
			}

			DMibError("No account number is free to restore the file owners");
		}

		void fg_ReplaceOwners(CStr const &_Directory, TCMap<int64, int64> const &_Users, TCMap<int64, int64> const &_Groups)
		{
			fg_ForEachEntry
				(
					_Directory
					, [&](CStr const &_Path, struct stat const &_Info)
					{
						auto *pUser = _Users.f_FindEqual(int64(uint32(_Info.st_uid)));
						auto *pGroup = _Groups.f_FindEqual(int64(uint32(_Info.st_gid)));
						if (!pUser && !pGroup)
							return;

						if (lchown(_Path.f_GetStr(), pUser ? uid_t(*pUser) : uid_t(-1), pGroup ? gid_t(*pGroup) : gid_t(-1)) != 0 && errno != ENOENT)
							DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("lchown('{}') when restoring file owners") << _Path, errno));
					}
				)
			;
		}

		// Accounts can have swapped their numbers, so the files first get temporary numbers. Each step can be repeated after an interruption.
		void fg_ApplyAccountChange(CStr const &_File, CStr const &_Directory, CEJsonSorted &o_Table)
		{
			auto fNumbers = [&](ch8 const *_pKind, ch8 const *_pFrom, ch8 const *_pTo)
				{
					TCMap<int64, int64> Numbers;
					for (auto &Change : o_Table["Change"][_pKind].f_Array())
						Numbers[Change[_pFrom].f_Integer()] = Change[_pTo].f_Integer();

					return Numbers;
				}
			;

			if (!o_Table["Change"]["HasTemporaryIDs"].f_Boolean())
			{
				fg_ReplaceOwners(_Directory, fNumbers("Users", "Old", "Temporary"), fNumbers("Groups", "Old", "Temporary"));
				o_Table["Change"]["HasTemporaryIDs"] = true;
				fg_WriteAccountTable(_File, o_Table);
			}

			fg_ReplaceOwners(_Directory, fNumbers("Users", "Temporary", "New"), fNumbers("Groups", "Temporary", "New"));

			for (auto *pKind : {"Users", "Groups"})
			{
				for (auto &Change : o_Table["Change"][pKind].f_Array())
					o_Table[pKind][Change["Name"].f_String()]["ID"] = Change["New"].f_Integer();
			}
			o_Table.f_RemoveMember("Change");
			fg_WriteAccountTable(_File, o_Table);
		}

		// Returns the number that the account has in this guest, after creating it if it is missing.
		TCOptional<int64> fg_RestoreAccount(bool _bUser, CStr const &_Name, CEJsonSorted const &_Account)
		{
			try
			{
				CStr ID;
				if (!_bUser && !NSys::fg_UserManagement_GroupExists(_Name, ID))
					NSys::fg_UserManagement_CreateGroup(_Name, ID);
				else if (_bUser && !NSys::fg_UserManagement_UserExists(_Name, ID))
				{
					NSys::fg_UserManagement_CreateUser
						(
							_Account["Group"].f_String()
							, _Name
							, ""
							, _Name
							, _Account["Home"].f_String()
							, ID
							, _Account["HasShell"].f_Boolean() ? NSys::EUserManagementCreateUserFlag_ShellAccess : NSys::EUserManagementCreateUserFlag_None
						)
					;
				}

				return fg_AccountID(ID);
			}
			catch ([[maybe_unused]] CException const &_Exception)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to restore the account '{}', so no account gets its files: {}", _Name, _Exception);
			}

			return {};
		}
	}
#endif

	// Record the accounts before any file belongs to them.
	void CAppManagerActor::CEnvironmentAgentRole::fsp_CreateApplicationAccounts
		(
			CApplicationSettings const &_Settings
			, TCFunction<void (CStr const &_Info)> const &_fLogInfo
			, CStr const &_Directory
			, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
		)
	{
		CStr Home = _Directory / ".home";
		fsp_CreateApplicationUserGroup(_Settings, _fLogInfo, Home, _pUniqueUserGroup);

#ifndef DPlatformFamily_Windows
		CStr File = CFile::fs_GetPath(CFile::fs_GetPath(_Directory)) / gc_pAccountTableFile;
		CEJsonSorted Accounts(EJsonType_Object);
		auto fAddGroup = [&](CStr const &_Name)
			{
				CStr ID;
				if (!_Name.f_IsEmpty() && NSys::fg_UserManagement_GroupExists(_Name, ID))
					Accounts["Groups"][_Name]["ID"] = fg_AccountID(ID);
			}
		;

		if (!_Settings.m_RunAsGroup.f_IsEmpty())
			fAddGroup(_pUniqueUserGroup->f_GetGroup(_Settings.m_RunAsGroup));

		CStr UserID;
		CStr User = _pUniqueUserGroup->f_GetUser(_Settings.m_RunAsUser);
		if (!_Settings.m_RunAsUser.f_IsEmpty() && NSys::fg_UserManagement_UserExists(User, UserID))
		{
			CGuestUser GuestUser = fg_GetGuestUser(User);
			fAddGroup(GuestUser.m_Group);

			auto &Account = Accounts["Users"][User];
			Account["ID"] = fg_AccountID(UserID);
			Account["Group"] = GuestUser.m_Group;
			Account["Home"] = GuestUser.m_Home;
			Account["HasShell"] = GuestUser.m_bHasShell;
		}

		CEJsonSorted OldTable = fg_ReadAccountTable(File);

		// Owners can only be changed while no application runs
		for (auto *pKind : {"Groups", "Users"})
		{
			auto *pAccounts = Accounts.f_GetMember(pKind);
			auto *pOldAccounts = OldTable.f_GetMember(pKind);
			if (!pAccounts || !pOldAccounts)
				continue;

			for (auto &Entry : pAccounts->f_Object())
			{
				if (auto *pOld = pOldAccounts->f_GetMember(Entry.f_Name()); pOld && (*pOld)["ID"].f_Integer() != Entry.f_Value()["ID"].f_Integer())
					DMibError(fg_Format("The number of the account '{}' has changed. Restart the environment to change the owners of its files.", Entry.f_Name()));
			}
		}

		CEJsonSorted Table = OldTable;
		for (auto *pKind : {"Groups", "Users"})
		{
			if (auto *pAccounts = Accounts.f_GetMember(pKind))
			{
				for (auto &Entry : pAccounts->f_Object())
					Table[pKind][Entry.f_Name()] = Entry.f_Value();
			}
		}

		if (Table != OldTable)
			fg_WriteAccountTable(File, Table);
#endif
	}

	// Call this before any application uses the storage. An error has to keep all applications from starting, since files can belong to the account of
	// another application then. Returns false if an account could not
	// be created, which a later call can do after more packages were installed.
	// That call leaves the other accounts alone, since their applications can run.
	bool CAppManagerActor::CEnvironmentAgentRole::fsp_RestoreApplicationAccounts(CStr const &_DataRoot, bool _bOnlyUnavailable)
	{
#ifndef DPlatformFamily_Windows
		CStr File = _DataRoot / gc_pAccountTableFile;
		CStr Directory = _DataRoot / "App";
		CEJsonSorted Table = fg_ReadAccountTable(File);

		if (Table.f_GetMember("Change"))
			fg_ApplyAccountChange(File, Directory, Table);

		struct CAccountChange
		{
			bool m_bUser = false;
			CStr m_Name;
			int64 m_OldID = 0;
			TCOptional<int64> m_NewID;
		};

		TCVector<CAccountChange> AccountChanges;
		bool bComplete = true;
		TCSet<int64> UsedIDs;
		for (auto *pKind : {"Groups", "Users"})
		{
			bool bUser = pKind == CStr("Users");
			auto *pAccounts = Table.f_GetMember(pKind, EJsonType_Object);
			if (!pAccounts)
				continue;

			for (auto &Entry : pAccounts->f_Object())
			{
				int64 OldID = Entry.f_Value()["ID"].f_Integer();
				UsedIDs[OldID];
				if (_bOnlyUnavailable && (OldID < gc_FirstReservedID || OldID > gc_LastReservedID))
					continue;

				auto NewID = fg_RestoreAccount(bUser, Entry.f_Name(), Entry.f_Value());
				if (!NewID)
					bComplete = false;
				if (NewID && *NewID == OldID)
					continue;

				AccountChanges.f_Insert(CAccountChange{.m_bUser = bUser, .m_Name = Entry.f_Name(), .m_OldID = OldID, .m_NewID = NewID});
			}
		}

		// Keep the number of an unavailable account if none of the accounts that exist now has it
		TCVector<CAccountChange> NeededChanges;
		for (auto &AccountChange : AccountChanges)
		{
			bool bReserved = AccountChange.m_OldID >= gc_FirstReservedID && AccountChange.m_OldID <= gc_LastReservedID;
			if (AccountChange.m_NewID || !bReserved || fg_IsAccountID(AccountChange.m_bUser, AccountChange.m_OldID))
				NeededChanges.f_Insert(fg_Move(AccountChange));
		}

		if (NeededChanges.f_IsEmpty())
			return bComplete;

		fg_ForEachEntry
			(
				Directory
				, [&](CStr const &_Path, struct stat const &_Info)
				{
					UsedIDs[int64(uint32(_Info.st_uid))];
					UsedIDs[int64(uint32(_Info.st_gid))];
				}
			)
		;

		CEJsonSorted Change(EJsonType_Object);
		Change["HasTemporaryIDs"] = false;
		Change["Users"].f_Array();
		Change["Groups"].f_Array();
		for (auto &AccountChange : NeededChanges)
		{
			CEJsonSorted ChangeJson(EJsonType_Object);
			ChangeJson["Name"] = AccountChange.m_Name;
			ChangeJson["Old"] = AccountChange.m_OldID;
			ChangeJson["Temporary"] = fg_TakeReservedID(AccountChange.m_bUser, UsedIDs);
			ChangeJson["New"] = AccountChange.m_NewID ? *AccountChange.m_NewID : fg_TakeReservedID(AccountChange.m_bUser, UsedIDs);
			Change[AccountChange.m_bUser ? "Users" : "Groups"].f_Insert(fg_Move(ChangeJson));
		}

		Table["Change"] = fg_Move(Change);
		fg_WriteAccountTable(File, Table);
		fg_ApplyAccountChange(File, Directory, Table);

		return bComplete;
#else
		return true;
#endif
	}
}
