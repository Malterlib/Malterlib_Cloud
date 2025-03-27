// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Cryptography/RandomID>
#include <Mib/CommandLine/TableRenderer>

#include "Malterlib_Cloud_App_CodeSigningManager.h"

namespace NMib::NCloud::NCodeSigningManager
{
	void CCodeSigningManagerActor::fp_BuildCommandLine(CDistributedAppCommandLineSpecification &o_CommandLine)
	{
		CDistributedAppActor::fp_BuildCommandLine(o_CommandLine);

		o_CommandLine.f_SetProgramDescription("Malterlib Code Signing Manager", "Manage certificate authorities and signing certificates for remote file signing.");

		auto AuthorityManagement = o_CommandLine.f_AddSection("Authority Management", "Create, inspect and synchronize certificate authorities.");

		auto SettingsOption_EllipticCurveType = "EllipticCurveType?"_o=
			{
				"Names"_o= _o["--elliptic-curve-type"]
				, "Default"_o= "secp521r1"
				, "Type"_o= COneOf{"secp384r1", "secp521r1"}
				, "Description"_o= "Choose secp384r1 or secp521r1 (default) for the classical key. The curve is still validated with --rsa-size."
			}
		;

		auto SettingsOption_RSASize = "RSASize?"_o=
			{
				"Names"_o= _o["--rsa-size"]
				, "Type"_o= 4096
				, "Description"_o= "Generate a classical RSA key of the specified size. The minimum is 3072 bits."
			}
		;

		auto SettingsOption_Authority = "Authority?"_o=
			{
				"Names"_o= _o["--authority"]
				, "Default"_o= ""
				, "Type"_o= ""
				, "Description"_o= "Select the certificate authority by name."
			}
		;

		auto fStripDefault = [](auto &&_Template)
			{
				auto Return = _Template;
				Return.m_Value.f_RemoveMember("Default");
				return Return;
			}
		;
		auto fStripOptional = [](auto &&_Template)
			{
				auto Return = _Template;
				Return.m_Key = Return.m_Key.f_Replace("?", "");
				return Return;
			}
		;

		AuthorityManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--authority-create"]
					, "Description"_o= "Create a self-signed classical root and an unsigned SLH-DSA-SHAKE-256f root for one authority.\n"
					, "Options"_o=
					{
						"Name"_o=
						{
							"Names"_o= _o["--name"]
							, "Type"_o= ""
							, "Description"_o= "Choose a unique authority name in hostname form."
						}
						, SettingsOption_EllipticCurveType
						, SettingsOption_RSASize
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_AuthorityCreate(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		AuthorityManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--authority-list"]
					, "Description"_o= "Show known authorities and their status."
					, "Options"_o=
					{
						"Verbose?"_o=
						{
							"Names"_o= _o["--verbose", "-v"]
							, "Default"_o= false
							, "Description"_o= "Show the classical key type and which secrets managers report any version of the authority."
						}
						, SettingsOption_Authority
						, CTableRenderHelper::fs_OutputTypeOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_AuthorityList(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		AuthorityManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--authority-resync"]
					, "Description"_o= "Copy both root certificates and their private keys to the connected secrets managers."
					, "Options"_o=
					{
						SettingsOption_Authority
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_AuthorityResync(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		AuthorityManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--authority-info"]
					, "Description"_o= "Print both root certificates, the classical key type and the creation and modification times as JSON."
					, "Options"_o=
					{
						"Name"_o=
						{
							"Names"_o= _o["--name"]
							, "Type"_o= ""
							, "Description"_o= "Select the authority to inspect by name."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_AuthorityInfo(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		auto SigningCertManagement = o_CommandLine.f_AddSection("Signing Cert Management", "Issue, inspect, synchronize and renew signing certificates.");

		auto SettingsOption_SigningCert = "SigningCert?"_o=
			{
				"Names"_o= _o["--signing-cert"]
				, "Default"_o= ""
				, "Type"_o= ""
				, "Description"_o= "Name the signing certificate within its authority."
			}
		;

		SigningCertManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--signing-cert-create"]
					, "Description"_o= "Generate both keys and have the authority issue classical and ML-DSA-87 certificates under one name.\n"
					, "Options"_o=
					{
						fStripOptional(fStripDefault(SettingsOption_Authority))
						, fStripOptional(fStripDefault(SettingsOption_SigningCert))
						, SettingsOption_EllipticCurveType
						, SettingsOption_RSASize
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_SigningCertCreate(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		SigningCertManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--signing-cert-list"]
					, "Description"_o= "Show signing certificates, their authorities and their status."
					, "Options"_o=
					{
						"Verbose?"_o=
						{
							"Names"_o= _o["--verbose", "-v"]
							, "Default"_o= false
							, "Description"_o= "Show the classical key type and which secrets managers report any version of the signing certificates."
						}
						, SettingsOption_Authority
						, SettingsOption_SigningCert
						, CTableRenderHelper::fs_OutputTypeOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_SigningCertList(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		SigningCertManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--signing-cert-resync"]
					, "Description"_o= "Copy both signing certificates and their matching private keys to the connected secrets managers."
					, "Options"_o=
					{
						SettingsOption_Authority
						, SettingsOption_SigningCert
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_SigningCertResync(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		SigningCertManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--signing-cert-reissue-certificate"]
					, "Description"_o= "Generate new keys and reissue both certificates if the classical certificate expires before the cutoff."
					, "Options"_o=
					{
						"Days?"_o=
						{
							"Names"_o= _o["--days"]
							, "Default"_o= 365
							, "Description"_o= "Set the cutoff this many days from now. The default is 365 days."
						}
						, SettingsOption_Authority
						, SettingsOption_SigningCert
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_SigningCertReissue(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
	}
}
