// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_CodeSigningManager.h"

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/CommandLine/TableRenderer>
#include <Mib/Concurrency/LogError>

namespace NMib::NCloud::NCodeSigningManager
{
	bool CCodeSigningManagerActor::CAuthority::fs_IsValidName(CStr const &_Name)
	{
		return fg_IsValidHostname(_Name);
	}

	CStr CCodeSigningManagerActor::CSigningCertKey::f_GetSecretIDName() const
	{
		return "{}#{}"_f << m_Authority << m_Name;
	}

	CSecretsManager::CSecretID CCodeSigningManagerActor::CSigningCertKey::f_GetSecretID() const
	{
		CSecretsManager::CSecretID SecretID;
		SecretID.m_Folder = mcp_pSigningCertPublicFolder;
		SecretID.m_Name = f_GetSecretIDName();

		return SecretID;
	}

	void CCodeSigningManagerActor::fp_SigningCert_StoreSecrets
		(
			TCVector<TCTrustedActor<CSecretsManager>> const &_SecretManagers
			, CAuthority const &_Authority
			, CSigningCertKey const &_SigningCertKey
			, CPublicKeySetting const &_PublicKeySetting
			, CTime const &_Created
			, CTime const &_Modified
			, CCertificateAndKey const &_Certificate
			, TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> &o_PublicStoreResultsAsync
			, TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> &o_PrivateStoreResultsAsync
		)
	{
		CSecretsManager::CSecretProperties PublicProperties;
		CSecretsManager::CSecretID PublicSecretID;
		{
			PublicSecretID.m_Folder = mcp_pSigningCertPublicFolder;
			PublicSecretID.m_Name = _SigningCertKey.f_GetSecretIDName();

			TCMap<CStrSecure, CStrSecure> Secret;
			Secret["Certificate"] = _Certificate.m_Certificate.f_ToString();
			Secret["CA"] = _Authority.m_Certificate.f_ToString();
			Secret["PostQuantumCertificate"] = _Certificate.m_PostQuantumCertificate.f_ToString();
			Secret["PostQuantumCA"] = _Authority.m_PostQuantumCertificate.f_ToString();

			PublicProperties.f_SetSecret(Secret);
			PublicProperties.f_SetSemanticID(CStrSecure::CFormat(CStr(mcp_pSigningCertSemanticPrefix) + "{}") << _SigningCertKey.f_GetSecretIDName());
			PublicProperties.f_SetMetadata("KeyType", fg_PublicKeySettingToString(_PublicKeySetting));
			PublicProperties.f_SetTags(TCSet<CStrSecure>{"Public"});

			PublicProperties.m_Created = _Created;
			PublicProperties.m_Modified = _Modified;
		}

		CSecretsManager::CSecretProperties PrivateProperties;
		CSecretsManager::CSecretID PrivateSecretID;
		{
			PrivateSecretID.m_Folder = mcp_pSigningCertPrivateFolder;
			PrivateSecretID.m_Name = _SigningCertKey.f_GetSecretIDName();

			TCMap<CStrSecure, CStrSecure> Secret;
			Secret["PrivateKey"] = _Certificate.m_Key.f_ToString();
			Secret["PostQuantumPrivateKey"] = _Certificate.m_PostQuantumKey.f_ToString();

			PrivateProperties.f_SetSecret(Secret);
			PrivateProperties.f_SetSemanticID(CStrSecure::CFormat(CStr(mcp_pSigningCertSemanticPrefix) + "{}") << _SigningCertKey.f_GetSecretIDName());
			PrivateProperties.f_SetMetadata("KeyType", fg_PublicKeySettingToString(_PublicKeySetting));
			PrivateProperties.f_SetTags(TCSet<CStrSecure>{"Private"});

			PrivateProperties.m_Created = _Created;
			PrivateProperties.m_Modified = _Modified;
		}

		for (auto &SecretManager : _SecretManagers)
			fsp_StoreSecretPair(SecretManager, PrivateSecretID, PrivateProperties, PublicSecretID, PublicProperties, o_PublicStoreResultsAsync, o_PrivateStoreResultsAsync);
	}

	auto CCodeSigningManagerActor::fp_GenerateSigningCertCertificate
		(
			CStr _AuthorityName
			, CCertificateAndKey _AuthorityCertificates
			, CPublicKeySetting _PublicKeySetting
			, CStr _SigningCertName
		)
		-> TCFuture<CCertificateAndKey>
	{
		CCertificateAndKey AuthorityCertificate = co_await fp_Authority_FetchPrivateKeys(fg_Move(_AuthorityName), fg_Move(_AuthorityCertificates));

		co_return co_await
			(
				g_ConcurrentDispatch / [AuthorityCertificate = fg_Move(AuthorityCertificate), _PublicKeySetting, _SigningCertName]
				{
					TCMap<CStr, CStr> RelativeDistinguishedNames;

					RelativeDistinguishedNames["OU"] = "codesign.signingcert";
					RelativeDistinguishedNames["O"] = "malterlib.org";

					CCertificateSignOptions SignOptions;
					SignOptions.m_Serial = (fg_GetRandom() & TCLimitsInt<int32>::mc_Max) | 2; // Reserve serial number 1 for the roots.
					SignOptions.m_Days = 365 * 10;
					SignOptions.f_AddExtension_AuthorityKeyIdentifier();

					CCertificateOptions Options;
					Options.m_CommonName = _SigningCertName;
					Options.m_RelativeDistinguishedNames = RelativeDistinguishedNames;
					Options.m_KeySetting = _PublicKeySetting;

					Options.f_AddExtension_BasicConstraints(false);
					Options.f_AddExtension_KeyUsage(EKeyUsage_DigitalSignature);
					Options.f_AddExtension_ExtendedKeyUsage(EExtendedKeyUsage_CodeSigning);

					CCertificateAndKey SigningCertCertificate;

					auto fIssue = [&](CByteVector const &_CACertificate, CSecureByteVector const &_CAKey, CByteVector &o_Certificate, CSecureByteVector &o_Key)
						{
							CByteVector CertRequestData;
							CCertificate::fs_GenerateClientCertificateRequest(Options, CertRequestData, o_Key);
							CCertificate::fs_SignClientCertificate(_CACertificate, _CAKey, CertRequestData, o_Certificate, SignOptions);
						}
					;

					fIssue(AuthorityCertificate.m_Certificate, AuthorityCertificate.m_Key, SigningCertCertificate.m_Certificate, SigningCertCertificate.m_Key);

					Options.m_KeySetting = CPublicKeySettings_MlDsa_87{};
					fIssue
						(
							AuthorityCertificate.m_PostQuantumCertificate
							, AuthorityCertificate.m_PostQuantumKey
							, SigningCertCertificate.m_PostQuantumCertificate
							, SigningCertCertificate.m_PostQuantumKey
						)
					;

					return SigningCertCertificate;
				}
			)
		;
	}

	TCFuture<uint32> CCodeSigningManagerActor::fp_CommandLine_SigningCertCreate(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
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

		CStr SigningCertName = _Params["SigningCert"].f_String();
		CStr Authority = _Params["Authority"].f_String();

		if (!CAuthority::fs_IsValidName(Authority))
			co_return Auditor.f_Exception("Authority name '{}' must be a valid hostname"_f << Authority);

		if (!CSigningCert::fs_IsValidName(SigningCertName))
			co_return Auditor.f_Exception("Signing certificate name '{}' must be a valid hostname"_f << SigningCertName);

		if (SigningCertName.f_GetLen() > mcp_MaxCommonNameLength)
			co_return Auditor.f_Exception("Signing certificate name '{}' exceeds the limit of {} characters"_f << SigningCertName << mcp_MaxCommonNameLength);

		CSigningCertKey SigningCertKey;
		SigningCertKey.m_Authority = Authority;
		SigningCertKey.m_Name = SigningCertName;

		CAuthority *pAuthority = nullptr;

		auto OnResume = co_await fg_OnResume
			(
				[&]() -> NException::CExceptionPointer
				{
					if (mp_State.m_bStoppingApp || f_IsDestroyed())
						return DMibErrorInstance("The code signing manager is stopping");

					if (mp_SecretsManagerSubscription.m_Actors.f_IsEmpty())
						return DMibErrorInstance("Connect a secrets manager before creating a certificate");

					pAuthority = mp_Authorities.f_FindEqual(Authority);

					if (!pAuthority)
						return DMibErrorInstance("Unknown certificate authority '{}'"_f << Authority);

					return {};
				}
			)
		;

		CStr AuthorityNameCopy = pAuthority->f_GetName();
		CCertificateAndKey AuthorityCertificates{.m_Certificate = pAuthority->m_Certificate, .m_PostQuantumCertificate = pAuthority->m_PostQuantumCertificate};
		auto SigningCertCertificate = co_await fp_GenerateSigningCertCertificate(fg_Move(AuthorityNameCopy), fg_Move(AuthorityCertificates), PublicKeySetting, SigningCertName);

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

		if (mp_SigningCerts.f_FindEqual(SigningCertKey))
			co_return Auditor.f_Exception("A signing certificate named '{}' already exists under this authority"_f << SigningCertName);

		{
			TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> PublicStoreResultsAsync;
			TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> PrivateStoreResultsAsync;
			fp_SigningCert_StoreSecrets
				(
					AllSecretManagers
					, *pAuthority
					, SigningCertKey
					, PublicKeySetting
					, Now
					, Now
					, SigningCertCertificate
					, PublicStoreResultsAsync
					, PrivateStoreResultsAsync
				)
			;

			auto PublicStoreResults = co_await fg_AllDoneWrapped(PublicStoreResultsAsync);
			auto PrivateStoreResults = co_await fg_AllDoneWrapped(PrivateStoreResultsAsync);

			for (auto &StoreResult : PublicStoreResults)
			{
				auto &WeakSecretsManager = PublicStoreResults.fs_GetKey(StoreResult);

				if (!StoreResult)
				{
					SecretManagers.f_Remove(WeakSecretsManager);

					CStr ErrorDescription = "Cannot store the signing certificates on '{}': {}"_f << SecretManagerDescriptions[WeakSecretsManager] << StoreResult.f_GetExceptionStr();

					DMibLog(Error, "{}", ErrorDescription);
					*_pCommandLine %= "{}\n"_f << ErrorDescription;
				}
			}

			for (auto &StoreResult : PrivateStoreResults)
			{
				auto &WeakSecretsManager = PrivateStoreResults.fs_GetKey(StoreResult);

				if (!StoreResult)
				{
					SecretManagers.f_Remove(WeakSecretsManager);

					CStr ErrorDescription = "Cannot store the private keys on '{}': {}"_f << SecretManagerDescriptions[WeakSecretsManager] << StoreResult.f_GetExceptionStr();

					DMibLog(Error, "{}", ErrorDescription);
					*_pCommandLine %= "{}\n"_f << ErrorDescription;
				}
			}

			if (SecretManagers.f_IsEmpty())
			{
				*_pCommandLine %= "No secrets manager confirmed both the certificate and private key writes.\n";

				co_return 1;
			}

			Auditor.f_Info("Issued classical and ML-DSA-87 certificates for '{}'"_f << SigningCertKey);
		}

		co_return 0;
	}
}
