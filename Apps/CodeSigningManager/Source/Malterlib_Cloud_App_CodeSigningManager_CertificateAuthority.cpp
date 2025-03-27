// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_CodeSigningManager.h"

#include <Mib/Concurrency/LogError>

namespace NMib::NCloud::NCodeSigningManager
{
	CStr const &CCodeSigningManagerActor::CAuthority::f_GetName() const
	{
		return TCMap<CStr, CAuthority>::fs_GetKey(*this);
	}

	CSecretsManager::CSecretID CCodeSigningManagerActor::CAuthority::f_GetPrivateSecretID() const
	{
		CSecretsManager::CSecretID SecretID;
		SecretID.m_Folder = mcp_pAuthorityPrivateFolder;
		SecretID.m_Name = f_GetName();

		return SecretID;
	}

	// A secrets manager can hold an older version under the same name. Return both keys only if they match the supplied certificates.
	TCFuture<CCodeSigningManagerActor::CCertificateAndKey> CCodeSigningManagerActor::fp_Authority_FetchPrivateKeys(CStr _AuthorityName, CCertificateAndKey _Certificates)
	{
		CStr AuthorityName = fg_Move(_AuthorityName);
		CAuthority *pAuthority = nullptr;

		auto OnResume = co_await fg_OnResume
			(
				[&, AuthorityName]() -> NException::CExceptionPointer
				{
					if (mp_State.m_bStoppingApp || f_IsDestroyed())
						return DMibErrorInstance("The code signing manager is stopping");

					pAuthority = mp_Authorities.f_FindEqual(AuthorityName);
					if (!pAuthority)
						return DMibErrorInstance("Unknown certificate authority '{}'"_f << AuthorityName);

					return {};
				}
			)
		;

		CSecretsManager::CSecretID PrivateSecretID = pAuthority->f_GetPrivateSecretID();

		TCVector<TCWeakDistributedActor<CSecretsManager>> SecretManagers;
		for (auto &Entry : pAuthority->m_SecretsManagers)
			SecretManagers.f_Insert(pAuthority->m_SecretsManagers.fs_GetKey(Entry));

		if (SecretManagers.f_IsEmpty())
			co_return DMibErrorInstance("No secrets manager is available for authority '{}'"_f << AuthorityName);

		for (auto &WeakSecretManager : SecretManagers)
		{
			auto SecretManager = WeakSecretManager.f_Lock();
			if (!SecretManager)
				continue;

			auto SecretResult = co_await SecretManager.f_CallActor(&CSecretsManager::f_GetSecret)(PrivateSecretID).f_Wrap();
			if (!SecretResult)
			{
				DMibLog(Warning, "Cannot read the private keys for authority '{}': {}", AuthorityName, SecretResult.f_GetExceptionStr());
				continue;
			}

			auto &Secret = *SecretResult;
			if (Secret.f_GetTypeID() != CSecretsManager::ESecretType_StringMap)
			{
				DMibLog(Warning, "Expected a string map for the private secret of authority '{}'", AuthorityName);
				continue;
			}

			auto &SecretValues = Secret.f_Get<CSecretsManager::ESecretType_StringMap>();
			auto *pPrivateKey = SecretValues.f_FindEqual("PrivateKey");
			auto *pPostQuantumPrivateKey = SecretValues.f_FindEqual("PostQuantumPrivateKey");
			if (!pPrivateKey || !pPostQuantumPrivateKey)
			{
				DMibLog(Warning, "The private record for authority '{}' requires both PrivateKey and PostQuantumPrivateKey", AuthorityName);
				continue;
			}

			_Certificates.m_Key = CSecureByteVector::fs_FromString(*pPrivateKey);
			_Certificates.m_PostQuantumKey = CSecureByteVector::fs_FromString(*pPostQuantumPrivateKey);
			if (!fsp_AreKeysOfCertificates(_Certificates))
			{
				DMibLog(Warning, "Skipping keys for authority '{}'. Could not match both keys to their certificates.", AuthorityName);
				continue;
			}

			co_return fg_Move(_Certificates);
		}

		co_return DMibErrorInstance("Could not verify both private keys for authority '{}' from any one secrets manager"_f << AuthorityName);
	}

	TCFuture<void> CCodeSigningManagerActor::fp_Authority_Add(TCDistributedActor<CSecretsManager> _SecretsManager, CSecretsManager::CSecretID _SecretID)
	{
		auto Properties = co_await _SecretsManager.f_CallActor(&CSecretsManager::f_GetSecretProperties)(_SecretID);

		if (!Properties.m_SemanticID)
		{
			DMibLog(Warning, "Secret '{}' has no semantic ID", _SecretID);
			co_return {};
		}

		if (!Properties.m_SemanticID->f_StartsWith(mcp_pAuthoritySemanticPrefix))
		{
			DMibLog(Warning, "Unexpected authority prefix in the semantic ID of secret '{}'", _SecretID);
			co_return {};
		}

		CStr AuthorityName = Properties.m_SemanticID->f_RemovePrefix(mcp_pAuthoritySemanticPrefix);

		if (!CAuthority::fs_IsValidName(AuthorityName))
		{
			DMibLog(Warning, "Secret '{}' has an invalid authority name in its semantic ID: {}", _SecretID, AuthorityName);
			co_return {};
		}

		if (AuthorityName != _SecretID.m_Name)
		{
			DMibLog(Warning, "The name of secret '{}' differs from the authority name '{}'", _SecretID, AuthorityName);
			co_return {};
		}

		if (!Properties.m_Secret)
		{
			DMibLog(Warning, "Secret '{}' has no value", _SecretID);
			co_return {};
		}

		if (Properties.m_Secret->f_GetTypeID() != CSecretsManager::ESecretType_StringMap)
		{
			DMibLog(Warning, "Expected a string map in secret '{}'", _SecretID);
			co_return {};
		}

		auto &Secrets = Properties.m_Secret->f_Get<CSecretsManager::ESecretType_StringMap>();

		auto *pCertificate = Secrets.f_FindEqual("Certificate");
		auto *pPostQuantumCertificate = Secrets.f_FindEqual("PostQuantumCertificate");
		if (!pCertificate || !pPostQuantumCertificate)
		{
			DMibLog(Warning, "Secret '{}' requires both Certificate and PostQuantumCertificate", _SecretID);
			co_return {};
		}

		if (!Properties.m_Metadata)
		{
			DMibLog(Warning, "Secret '{}' has no metadata", _SecretID);
			co_return {};
		}

		auto &MetaData = *Properties.m_Metadata;

		CPublicKeySetting PublicKeySetting = CPublicKeySettings_EC_Secp521r1{};
		if (auto *pKeyType = MetaData.f_FindEqual("KeyType"))
		{
			if (!pKeyType->f_IsString())
			{
				DMibLog(Warning, "KeyType must be a string in the metadata for secret '{}'", _SecretID);
				co_return {};
			}

			try
			{
				PublicKeySetting = fg_PublicKeySettingFromString(pKeyType->f_String());
			}
			catch (CException const &)
			{
				DMibLog(Warning, "Unknown KeyType '{}' in the metadata for secret '{}'", pKeyType->f_String(), _SecretID);
				co_return {};
			}
		}
		else
		{
			DMibLog(Warning, "Secret '{}' has no KeyType metadata", _SecretID);
			co_return {};
		}

		if (!Properties.m_Modified)
		{
			DMibLog(Warning, "Secret '{}' has no modification time", _SecretID);
			co_return {};
		}

		auto &ModifiedTime = *Properties.m_Modified;

		if (!Properties.m_Created)
		{
			DMibLog(Warning, "Secret '{}' has no creation time", _SecretID);
			co_return {};
		}

		auto &CreatedTime = *Properties.m_Created;

		auto &Authority = mp_Authorities[AuthorityName];
		if (!Authority.m_LastModified.f_IsValid() || Authority.m_SecretsManagers.f_IsEmpty() || ModifiedTime > Authority.m_LastModified)
		{
			Authority.m_Certificate = CByteVector::fs_FromString(*pCertificate);
			Authority.m_PostQuantumCertificate = CByteVector::fs_FromString(*pPostQuantumCertificate);
			Authority.m_PublicKeySetting = PublicKeySetting;
			Authority.m_LastModified = ModifiedTime;
			Authority.m_Created = CreatedTime;
		}

		Authority.m_SecretsManagers[_SecretsManager.f_Weak()] = ModifiedTime;
		fp_Authority_UseRemaining(Authority);
		fp_Authority_UpdateSensor(AuthorityName) > fg_LogError("Update sensors", "Cannot refresh the authority expiration sensor");

		co_return {};
	}

	// When no remaining manager reports the current modification time, an older version can become current.
	void CCodeSigningManagerActor::fp_Authority_UseRemaining(CAuthority &o_Authority)
	{
		TCVector<TCDistributedActor<CSecretsManager>> Remaining;
		for (auto &Modified : o_Authority.m_SecretsManagers)
		{
			if (Modified == o_Authority.m_LastModified)
			{
				fp_Authority_UpdateStatus(o_Authority, CDistributedAppSensorReporter::EStatusSeverity_Ok, "OK");
				return;
			}

			if (auto SecretsManager = o_Authority.m_SecretsManagers.fs_GetKey(Modified).f_Lock())
				Remaining.f_Insert(fg_Move(SecretsManager));
		}

		o_Authority.m_LastModified = {};

		CSecretsManager::CSecretID SecretID;
		SecretID.m_Folder = mcp_pAuthorityPublicFolder;
		SecretID.m_Name = o_Authority.f_GetName();

		for (auto &SecretsManager : Remaining)
			fp_Authority_Add(SecretsManager, SecretID) > fg_LogError("SecretsManager", "Cannot reload the authority certificates from a remaining secrets manager");
	}

	TCFuture<void> CCodeSigningManagerActor::fp_Authority_SecretsManagerAdded(TCDistributedActor<CSecretsManager> _SecretsManager, CTrustedActorInfo _Info)
	{
		CSecretsManager::CSubscribeToChanges SubscribeOptions;
		SubscribeOptions.m_SemanticID = CStr(mcp_pAuthoritySemanticPrefix) + "*";
		SubscribeOptions.m_TagsExclusive = {"Public"};
		SubscribeOptions.m_fOnChanges = g_ActorFunctor / [_SecretsManager, this](CSecretsManager::CSecretChanges _Changes) -> TCFuture<void>
			{
				TCFutureVector<void> AddSecretResults;
				for (auto &Changed : _Changes.m_Changed)
				{
					auto &SecretID = _Changes.m_Changed.fs_GetKey(Changed);

					fp_Authority_Add(_SecretsManager, SecretID) > AddSecretResults;
				}

				for (auto &Result : co_await fg_AllDoneWrapped(AddSecretResults))
				{
					if (!Result)
						DMibLog(Error, "Cannot load the authority certificates: {}", Result.f_GetExceptionStr());
				}

				for (auto &RemovedID : _Changes.m_Removed)
				{
					if (RemovedID.m_Folder != mcp_pAuthorityPublicFolder)
						continue;

					if (auto *pAuthority = mp_Authorities.f_FindEqual(RemovedID.m_Name))
					{
						if (pAuthority->m_SecretsManagers.f_FindEqual(_SecretsManager))
						{
							pAuthority->m_SecretsManagers.f_Remove(_SecretsManager);
							if (pAuthority->m_SecretsManagers.f_IsEmpty())
								mp_Authorities.f_Remove(RemovedID.m_Name);
							else
								fp_Authority_UseRemaining(*pAuthority);
						}
					}
				}

				co_return {};
			}
		;

		mp_AuthoritySubscriptions[_SecretsManager.f_Weak()] = co_await _SecretsManager.f_CallActor(&CSecretsManager::f_SubscribeToChanges)(fg_Move(SubscribeOptions));

		co_return {};
	}
}
