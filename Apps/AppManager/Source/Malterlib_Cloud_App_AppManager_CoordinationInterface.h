// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Cloud/VersionManager>
#include <Mib/Cloud/AppManager>

namespace NMib::NCloud::NAppManager
{
	struct CAppManagerCoordinationInterface : public NConcurrency::CActor
	{
		enum EProtocolVersion : uint32
		{
			EProtocolVersion_Min       = 0x103
			, EProtocolVersion_Current = 0x104
		};

		enum EAppChange
		{
			EAppChange_Update
			, EAppChange_Remove
			, EAppChange_AddKnownHosts
			, EAppChange_RemoveKnownHosts
		};

		using EUpdateStage = CAppManagerInterface::EUpdateStage;

		struct CVersionIDAndPlatform : public CVersionManager::CVersionIDAndPlatform
		{
			using CVersionManager::CVersionIDAndPlatform::CVersionIDAndPlatform;

			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			using CVersionManager::CVersionIDAndPlatform::operator =;
		};

		struct CAppInfo
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			CStr m_Group;
			CStr m_VersionManagerApplication;
			CVersionIDAndPlatform m_VersionID;
			NTime::CTime m_VersionTime;
			CVersionIDAndPlatform m_FailedVersionID;
			NTime::CTime m_FailedVersionTime;
			uint32 m_FailedVersionRetrySequence = 0;
			EUpdateStage m_UpdateStage = EUpdateStage::EUpdateStage_None;
			EUpdateStage m_WantUpdateStage = EUpdateStage::EUpdateStage_None;
			EDistributedAppUpdateType m_UpdateType = EDistributedAppUpdateType_Independent;
			uint64 m_UpdateStartSequence = TCLimitsInt<uint64>::mc_Max;
			bool m_bAutoUpdate = true;
		};

		struct CAppChange_Update : public CAppInfo
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			using CAppInfo::operator =;

			CStr m_Application;
		};

		struct CAppChange_Remove
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			CStr m_Application;
		};

		struct CAppChange_AddKnownHosts
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			CStr m_Group;
			CStr m_VersionManagerApplication;
			TCSet<CStr> m_KnownHosts;
		};

		struct CAppChange_RemoveKnownHosts
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			CStr m_Group;
			CStr m_VersionManagerApplication;
			TCSet<CStr> m_KnownHosts;
		};

		using CAppChange = TCStreamableVariant
			<
				EAppChange
				, NStorage::TCMember<CAppChange_Update, EAppChange_Update>
				, NStorage::TCMember<CAppChange_Remove, EAppChange_Remove>
				, NStorage::TCMember<CAppChange_AddKnownHosts, EAppChange_AddKnownHosts>
				, NStorage::TCMember<CAppChange_RemoveKnownHosts, EAppChange_RemoveKnownHosts>
			>
		;

		CAppManagerCoordinationInterface();
		~CAppManagerCoordinationInterface();

		virtual TCFuture<void> f_RemoveKnownHost(CStr _Group, CStr _Application, CStr _HostID) = 0;
		virtual TCFuture<bool> f_HasKnownHost(CStr _Group, CStr _Application, CStr _HostID) = 0;
		virtual auto f_SubscribeToAppChanges(TCActorFunctorWithID<TCFuture<void> (TCVector<CAppChange> _Changes, bool _bInitial)> _fOnChange) -> TCFuture<TCActorSubscriptionWithID<>> = 0;

		static constexpr ch8 const *mc_pDefaultNamespace = "com.malterlib/Cloud/AppManagerCoordination";
	};
}
