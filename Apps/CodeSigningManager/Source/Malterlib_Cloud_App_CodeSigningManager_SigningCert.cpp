// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_CodeSigningManager.h"

#include <Mib/Cryptography/PublicCrypto>

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/CommandLine/TableRenderer>
#include <Mib/Concurrency/LogError>

namespace NMib::NCloud::NCodeSigningManager
{
	CSecretsManager::CSecretID CCodeSigningManagerActor::CSigningCert::f_GetPrivateSecretID() const
	{
		CSecretsManager::CSecretID SecretID;
		SecretID.m_Folder = mcp_pSigningCertPrivateFolder;
		SecretID.m_Name = "{}#{}"_f << f_GetKey().m_Authority << f_GetKey().m_Name;

		return SecretID;
	}

	bool CCodeSigningManagerActor::CSigningCert::fs_IsValidName(CStr const &_Name)
	{
		return fg_IsValidHostname(_Name);
	}

	bool CCodeSigningManagerActor::fsp_IsKeyOfCertificate(CSecureByteVector const &_PrivateKey, CByteVector const &_Certificate)
	{
		try
		{
			auto PublicKey = CPublicCrypto::fs_GetPublicKeyFromPrivateKey(CPublicCrypto::fs_ConvertToDer_PrivateKey(_PrivateKey));

			return PublicKey == CCertificate::fs_GetCertificatePublicKey(_Certificate);
		}
		catch (CException const &_Exception)
		{
			DMibLog(Warning, "Cannot check whether the key matches the certificate: {}", _Exception);
		}

		return false;
	}

	bool CCodeSigningManagerActor::fsp_AreKeysOfCertificates(CCertificateAndKey const &_Certificates)
	{
		return fsp_IsKeyOfCertificate(_Certificates.m_Key, _Certificates.m_Certificate) && fsp_IsKeyOfCertificate(_Certificates.m_PostQuantumKey, _Certificates.m_PostQuantumCertificate);
	}

	// A secrets manager that missed a reissue can return the previous keys. Both must match the selected certificates.
	TCFuture<CCodeSigningManagerActor::CCertificateAndKey> CCodeSigningManagerActor::fp_SigningCert_FetchCertificateAndKey(CSigningCertKey _SigningCertKey)
	{
		CSigningCertKey SigningCertKey = fg_Move(_SigningCertKey);
		CSigningCert *pSigningCert = nullptr;

		auto OnResume = co_await fg_OnResume
			(
				[&, SigningCertKey]() -> NException::CExceptionPointer
				{
					if (mp_State.m_bStoppingApp || f_IsDestroyed())
						return DMibErrorInstance("The code signing manager is stopping");

					pSigningCert = mp_SigningCerts.f_FindEqual(SigningCertKey);
					if (!pSigningCert)
						return DMibErrorInstance("Unknown signing certificate '{}'"_f << SigningCertKey);

					return {};
				}
			)
		;

		CSecretsManager::CSecretID PrivateSecretID = pSigningCert->f_GetPrivateSecretID();
		CCertificateAndKey Certificates{.m_Certificate = pSigningCert->m_Certificate, .m_PostQuantumCertificate = pSigningCert->m_PostQuantumCertificate};

		TCVector<TCWeakDistributedActor<CSecretsManager>> SecretManagers;
		for (auto &Entry : pSigningCert->m_SecretsManagers)
			SecretManagers.f_Insert(pSigningCert->m_SecretsManagers.fs_GetKey(Entry));

		if (SecretManagers.f_IsEmpty())
			co_return DMibErrorInstance("No secrets manager is available for signing certificate '{}'"_f << SigningCertKey);

		for (auto &WeakSecretManager : SecretManagers)
		{
			auto SecretManager = WeakSecretManager.f_Lock();
			if (!SecretManager)
				continue;

			auto SecretResult = co_await SecretManager.f_CallActor(&CSecretsManager::f_GetSecret)(PrivateSecretID).f_Wrap();

			if (!SecretResult)
			{
				DMibLog(Warning, "Cannot read the private keys for signing certificate '{}': {}", SigningCertKey, SecretResult.f_GetExceptionStr());
				continue;
			}

			auto &Secret = *SecretResult;

			if (Secret.f_GetTypeID() != CSecretsManager::ESecretType_StringMap)
			{
				DMibLog(Warning, "Expected a string map for the private secret of signing certificate '{}'", SigningCertKey);
				continue;
			}

			auto &SecretValues = Secret.f_Get<CSecretsManager::ESecretType_StringMap>();
			auto *pPrivateKey = SecretValues.f_FindEqual("PrivateKey");
			auto *pPostQuantumPrivateKey = SecretValues.f_FindEqual("PostQuantumPrivateKey");
			if (!pPrivateKey || !pPostQuantumPrivateKey)
			{
				DMibLog(Warning, "The private record for signing certificate '{}' requires both PrivateKey and PostQuantumPrivateKey", SigningCertKey);
				continue;
			}

			Certificates.m_Key = CSecureByteVector::fs_FromString(*pPrivateKey);
			Certificates.m_PostQuantumKey = CSecureByteVector::fs_FromString(*pPostQuantumPrivateKey);

			if (!fsp_AreKeysOfCertificates(Certificates))
			{
				DMibLog(Warning, "Skipping keys for '{}'. Could not match both keys to their certificates.", SigningCertKey);
				continue;
			}

			co_return fg_Move(Certificates);
		}

		co_return DMibErrorInstance("Could not verify both private keys for signing certificate '{}' from any one secrets manager"_f << SigningCertKey);
	}

	TCFuture<void> CCodeSigningManagerActor::fp_SigningCert_Add(TCDistributedActor<CSecretsManager> _SecretsManager, CSecretsManager::CSecretID _SecretID)
	{
		auto Properties = co_await _SecretsManager.f_CallActor(&CSecretsManager::f_GetSecretProperties)(_SecretID);

		if (!Properties.m_SemanticID)
		{
			DMibLog(Warning, "Secret '{}' has no semantic ID", _SecretID);
			co_return {};
		}

		if (!Properties.m_SemanticID->f_StartsWith(mcp_pSigningCertSemanticPrefix))
		{
			DMibLog(Warning, "Unexpected signing certificate prefix in the semantic ID of secret '{}'", _SecretID);
			co_return {};
		}

		if (!Properties.m_Metadata)
		{
			DMibLog(Warning, "Secret '{}' has no metadata", _SecretID);
			co_return {};
		}

		auto &MetaData = *Properties.m_Metadata;

		auto AuthorityAndNameStr = Properties.m_SemanticID->f_RemovePrefix(mcp_pSigningCertSemanticPrefix);
		auto AuthorityAndName = AuthorityAndNameStr.f_Split("#");

		if (AuthorityAndName.f_GetLen() != 2)
		{
			DMibLog(Warning, "Secret '{}' needs an authority and certificate name separated by #, got '{}'", _SecretID, AuthorityAndNameStr);
			co_return {};
		}

		CSigningCertKey SigningCertKey;
		SigningCertKey.m_Authority = AuthorityAndName[0];
		SigningCertKey.m_Name = AuthorityAndName[1];

		if (!CAuthority::fs_IsValidName(SigningCertKey.m_Authority))
		{
			DMibLog(Warning, "Invalid authority name in the semantic ID of secret '{}'", _SecretID);
			co_return {};
		}

		if (!CSigningCert::fs_IsValidName(SigningCertKey.m_Name))
		{
			DMibLog(Warning, "Invalid signing certificate name in the semantic ID of secret '{}'", _SecretID);
			co_return {};
		}

		if (AuthorityAndNameStr != _SecretID.m_Name)
		{
			DMibLog(Warning, "The name of secret '{}' differs from the authority and certificate pair '{}'", _SecretID, AuthorityAndNameStr);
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

		auto &SigningCert = mp_SigningCerts[SigningCertKey];
		if (!SigningCert.m_LastModified.f_IsValid() || SigningCert.m_SecretsManagers.f_IsEmpty() || ModifiedTime > SigningCert.m_LastModified)
		{
			SigningCert.m_Certificate = CByteVector::fs_FromString(*pCertificate);
			SigningCert.m_PostQuantumCertificate = CByteVector::fs_FromString(*pPostQuantumCertificate);
			SigningCert.m_PublicKeySetting = PublicKeySetting;
			SigningCert.m_LastModified = ModifiedTime;
			SigningCert.m_Created = CreatedTime;
		}

		SigningCert.m_SecretsManagers[_SecretsManager.f_Weak()] = ModifiedTime;
		fp_SigningCert_UseRemaining(SigningCert);
		fp_SigningCert_UpdateSensor(SigningCert.f_GetKey()) > fg_LogError("Update sensors", "Cannot refresh the signing certificate expiration sensor");

		co_return {};
	}

	// When no remaining manager reports the current modification time, an older version can become current.
	void CCodeSigningManagerActor::fp_SigningCert_UseRemaining(CSigningCert &o_SigningCert)
	{
		TCVector<TCDistributedActor<CSecretsManager>> Remaining;
		for (auto &Modified : o_SigningCert.m_SecretsManagers)
		{
			if (Modified == o_SigningCert.m_LastModified)
			{
				fp_SigningCert_UpdateStatus(o_SigningCert, CDistributedAppSensorReporter::EStatusSeverity_Ok, "OK");
				return;
			}

			if (auto SecretsManager = o_SigningCert.m_SecretsManagers.fs_GetKey(Modified).f_Lock())
				Remaining.f_Insert(fg_Move(SecretsManager));
		}

		o_SigningCert.m_LastModified = {};

		CSecretsManager::CSecretID SecretID = o_SigningCert.f_GetKey().f_GetSecretID();

		for (auto &SecretsManager : Remaining)
			fp_SigningCert_Add(SecretsManager, SecretID) > fg_LogError("SecretsManager", "Cannot reload the signing certificates from a remaining secrets manager");
	}

	TCFuture<void> CCodeSigningManagerActor::fp_SigningCert_SecretsManagerAdded(TCDistributedActor<CSecretsManager> _SecretsManager, CTrustedActorInfo _Info)
	{
		CSecretsManager::CSubscribeToChanges SubscribeOptions;
		SubscribeOptions.m_SemanticID = CStr(mcp_pSigningCertSemanticPrefix) + "*";
		SubscribeOptions.m_TagsExclusive = {"Public"};
		SubscribeOptions.m_fOnChanges = g_ActorFunctor / [_SecretsManager, this](CSecretsManager::CSecretChanges _Changes) -> TCFuture<void>
			{
				TCFutureVector<void> AddSecretResults;
				for (auto &Changed : _Changes.m_Changed)
				{
					auto &SecretID = _Changes.m_Changed.fs_GetKey(Changed);

					fp_SigningCert_Add(_SecretsManager, SecretID) > AddSecretResults;
				}

				for (auto &Result : co_await fg_AllDoneWrapped(AddSecretResults))
				{
					if (!Result)
						DMibLog(Error, "Cannot load the signing certificates: {}", Result.f_GetExceptionStr());
				}

				for (auto &RemovedID : _Changes.m_Removed)
				{
					if (RemovedID.m_Folder != mcp_pSigningCertPublicFolder)
						continue;

					auto AuthorityAndNameStr = RemovedID.m_Name;
					auto AuthorityAndName = AuthorityAndNameStr.f_Split("#");

					if (AuthorityAndName.f_GetLen() != 2)
						continue;

					CSigningCertKey SigningCertKey;
					SigningCertKey.m_Authority = AuthorityAndName[0];
					SigningCertKey.m_Name = AuthorityAndName[1];
					if (auto *pSigningCert = mp_SigningCerts.f_FindEqual(SigningCertKey))
					{
						if (pSigningCert->m_SecretsManagers.f_FindEqual(_SecretsManager))
						{
							pSigningCert->m_SecretsManagers.f_Remove(_SecretsManager);
							if (pSigningCert->m_SecretsManagers.f_IsEmpty())
								mp_SigningCerts.f_Remove(SigningCertKey);
							else
								fp_SigningCert_UseRemaining(*pSigningCert);
						}
					}
				}

				co_return {};
			}
		;

		mp_SigningCertSubscriptions[_SecretsManager.f_Weak()] = co_await _SecretsManager.f_CallActor(&CSecretsManager::f_SubscribeToChanges)(fg_Move(SubscribeOptions));

		co_return {};
	}
}
