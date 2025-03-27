// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_CodeSigningManager.h"

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/CommandLine/TableRenderer>
#include <Mib/Concurrency/LogError>

namespace NMib::NCloud::NCodeSigningManager
{
	void CCodeSigningManagerActor::fp_Authority_StoreSecrets
		(
			TCVector<TCTrustedActor<CSecretsManager>> const &_SecretManagers
			, CStr const &_Name
			, CPublicKeySetting const &_PublicKeySetting
			, CTime const &_Created
			, CTime const &_Modified
			, CCertificateAndKey const &_Certificate
			, TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> &o_PublicStoreResultsAsync
			, TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> &o_PrivateStoreResultsAsync
		)
	{
		CSecretsManager::CSecretID PublicSecretID;
		CSecretsManager::CSecretProperties PublicProperties;
		{
			PublicSecretID.m_Folder = mcp_pAuthorityPublicFolder;
			PublicSecretID.m_Name = _Name;

			TCMap<CStrSecure, CStrSecure> PublicSecret;
			PublicSecret["Certificate"] = _Certificate.m_Certificate.f_ToString();
			PublicSecret["PostQuantumCertificate"] = _Certificate.m_PostQuantumCertificate.f_ToString();

			PublicProperties.f_SetSecret(PublicSecret);
			PublicProperties.f_SetSemanticID(CStrSecure::CFormat(CStr(mcp_pAuthoritySemanticPrefix) + "{}") << _Name);
			PublicProperties.f_SetMetadata("KeyType", fg_PublicKeySettingToString(_PublicKeySetting));
			PublicProperties.f_SetTags(TCSet<CStrSecure>{"Public"});

			PublicProperties.m_Created = _Created;
			PublicProperties.m_Modified = _Modified;
			PublicProperties.m_Immutable = true;
		}

		CSecretsManager::CSecretID PrivateSecretID;
		CSecretsManager::CSecretProperties PrivateProperties;
		{
			PrivateSecretID.m_Folder = mcp_pAuthorityPrivateFolder;
			PrivateSecretID.m_Name = _Name;

			TCMap<CStrSecure, CStrSecure> PrivateSecret;
			PrivateSecret["PrivateKey"] = _Certificate.m_Key.f_ToString();
			PrivateSecret["PostQuantumPrivateKey"] = _Certificate.m_PostQuantumKey.f_ToString();

			PrivateProperties.f_SetSecret(PrivateSecret);
			PrivateProperties.f_SetSemanticID(CStrSecure::CFormat(CStr(mcp_pAuthoritySemanticPrefix) + "{}") << _Name);
			PrivateProperties.f_SetMetadata("KeyType", fg_PublicKeySettingToString(_PublicKeySetting));
			PrivateProperties.f_SetTags(TCSet<CStrSecure>{"Private"});

			PrivateProperties.m_Created = _Created;
			PrivateProperties.m_Modified = _Modified;
			PrivateProperties.m_Immutable = true;
		}

		for (auto &SecretManager : _SecretManagers)
			fsp_StoreSecretPair(SecretManager, PrivateSecretID, PrivateProperties, PublicSecretID, PublicProperties, o_PublicStoreResultsAsync, o_PrivateStoreResultsAsync);
	}

	TCFuture<uint32> CCodeSigningManagerActor::fp_CommandLine_AuthorityCreate(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto Auditor = f_Auditor();

		CPublicKeySetting PublicKeySetting;

		if (auto *pRSASize = _Params.f_GetMember("RSASize", EJsonType_Integer))
		{
			if (pRSASize->f_Integer() < mcp_MinRSASize)
				co_return Auditor.f_Exception("The RSA key must have at least {} bits"_f << mcp_MinRSASize);

			PublicKeySetting = CPublicKeySettings_RSA(pRSASize->f_Integer());
		}
		else
			PublicKeySetting = fg_PublicKeySettingFromString(_Params["EllipticCurveType"].f_String());

		CStr Name = _Params["Name"].f_String();

		if (!CAuthority::fs_IsValidName(Name))
			co_return Auditor.f_Exception("Authority name '{}' must be a valid hostname"_f << Name);

		CStr CommonName = "Malterlib CodeSign CA {} - {nfh,sj16,sf0}"_f << Name << fg_GetHighEntropyRandomInteger<uint64>();
		if (CommonName.f_GetLen() > mcp_MaxCommonNameLength)
			co_return Auditor.f_Exception("Authority name '{}' exceeds the limit of {} characters"_f << Name << (mcp_MaxCommonNameLength - (CommonName.f_GetLen() - Name.f_GetLen())));

		auto OnResume = co_await fg_OnResume
			(
				[&]() -> NException::CExceptionPointer
				{
					if (mp_State.m_bStoppingApp || f_IsDestroyed())
						return DMibErrorInstance("The code signing manager is stopping");

					if (mp_SecretsManagerSubscription.m_Actors.f_IsEmpty())
						return DMibErrorInstance("Connect a secrets manager before creating a certificate");

					return {};
				}
			)
		;

		CCertificateAndKey CaCertificate = co_await
			(
				g_ConcurrentDispatch / [PublicKeySetting, CommonName]
				{
					CByteVector CaCertData;
					CSecureByteVector CaKeyData;

					CCertificateSignOptions SignOptions;
					SignOptions.m_Days = 365 * 100;

					CCertificateOptions Options;
					Options.m_CommonName = CommonName;
					Options.m_KeySetting = PublicKeySetting;
					Options.f_MakeCA();
					SignOptions.f_AddExtension_SubjectKeyIdentifier();

					CCertificateAndKey Certificate;

					CCertificate::fs_GenerateSelfSignedCertAndKey(Options, Certificate.m_Certificate, Certificate.m_Key, SignOptions);

					// The verifier trusts this root directly. Omitting its SLH-DSA self-signature saves 49,856 bytes of signature data.
					Options.m_KeySetting = CPublicKeySettings_SlhDsa_Shake_256f{};
					SignOptions.m_bUnsigned = true;
					CCertificate::fs_GenerateSelfSignedCertAndKey(Options, Certificate.m_PostQuantumCertificate, Certificate.m_PostQuantumKey, SignOptions);

					return Certificate;
				}
			)
		;

		NTime::CTime Now = NTime::CTime::fs_NowUTC();

		auto AllSecretManagers = fg_VectorFromContainer(mp_SecretsManagerSubscription.m_Actors);

		TCMap<TCWeakDistributedActor<CSecretsManager>, CTime> SecretManagers;
		TCMap<TCWeakDistributedActor<CSecretsManager>, CStr> SecretManagerDescriptions;

		for (auto &SecretManager : AllSecretManagers)
		{
			auto WeakSecretsManager = SecretManager.m_Actor.f_Weak();
			SecretManagers[WeakSecretsManager] = Now;
			SecretManagerDescriptions[WeakSecretsManager] = "{}"_f << SecretManager.m_TrustInfo.m_HostInfo;
		}

		if (mp_Authorities.f_FindEqual(Name))
			co_return Auditor.f_Exception("An authority named '{}' already exists"_f << Name);

		{
			TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> PublicStoreResultsAsync;
			TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> PrivateStoreResultsAsync;
			fp_Authority_StoreSecrets(AllSecretManagers, Name, PublicKeySetting, Now, Now, CaCertificate, PublicStoreResultsAsync, PrivateStoreResultsAsync);

			auto PublicResults = co_await fg_AllDoneWrapped(PublicStoreResultsAsync);
			auto PrivateResults = co_await fg_AllDoneWrapped(PrivateStoreResultsAsync);

			for (auto &SecretManager : AllSecretManagers)
			{
				auto WeakSecretsManager = SecretManager.m_Actor.f_Weak();
				auto *pPublicResult = PublicResults.f_FindEqual(WeakSecretsManager);
				auto *pPrivateResult = PrivateResults.f_FindEqual(WeakSecretsManager);

				// If the key write fails, the certificate write is skipped. Only the key result contains the original error.
				if (!pPrivateResult || !*pPrivateResult)
				{
					SecretManagers.f_Remove(WeakSecretsManager);

					CStr ErrorDescription
						= "Cannot store the private keys on '{}': {}"_f
						<< SecretManagerDescriptions[WeakSecretsManager]
						<< (pPrivateResult ? pPrivateResult->f_GetExceptionStr() : CStr("no result returned"))
					;

					DMibLog(Error, "{}", ErrorDescription);
					*_pCommandLine %= "{}\n"_f << ErrorDescription;
					continue;
				}

				if (!pPublicResult || !*pPublicResult)
				{
					SecretManagers.f_Remove(WeakSecretsManager);

					CStr ErrorDescription
						= "Cannot store the authority certificates on '{}': {}"_f
						<< SecretManagerDescriptions[WeakSecretsManager]
						<< (pPublicResult ? pPublicResult->f_GetExceptionStr() : CStr("no result returned"))
					;

					DMibLog(Error, "{}", ErrorDescription);
					*_pCommandLine %= "{}\n"_f << ErrorDescription;
					continue;
				}
			}

			if (SecretManagers.f_IsEmpty())
			{
				*_pCommandLine %= "No secrets manager confirmed both the certificate and private key writes.\n";

				*_pCommandLine
					%= "Before retrying, remove any partial copies of '{}' left by this attempt in '{}' and '{}'.\n"_f << Name << mcp_pAuthorityPublicFolder << mcp_pAuthorityPrivateFolder
				;

				co_return 1;
			}

			Auditor.f_Info("Created certificate authority '{}'"_f << Name);
		}

		co_return 0;
	}
}
