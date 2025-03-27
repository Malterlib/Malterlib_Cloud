# Code Signing Manager

Use `MalterlibCloud --code-signing-manager-sign-files --input PATH` to upload one file or directory.
Select a manager with `--host` if several are available. The manager filters the available
authority and signing certificate names by `--authority`, `--signing-cert` and the caller's
permissions. Exactly one combination must remain.

The caller needs both command access and permission to use the certificate.

- Command access requires `CodeSigningManager/Command/SignFiles` or `CodeSigningManager/CommandAll`.
- For each certificate, the manager checks for an exact or wildcard grant matching
  `CodeSigningManager/Sign/<authority>/<cert>` or `CodeSigningManager/SignAll`.

Use `Apps/CodeSigningManager/Tools/SetupClientPermissions.sh` to grant client access. With
`--authority` alone, it grants `CodeSigningManager/Sign/<authority>/*` for all certificates under
that authority. `SetupManagerPermissions.sh` configures the manager roles and their access to
SecretsManager.

Each authority has a self-signed classical root and an unsigned SLH-DSA-SHAKE-256f root.
Within an authority, each signing certificate name identifies a classical and an ML-DSA-87 certificate.

For `--authority-create` and `--signing-cert-create`, the classical key defaults to `secp521r1`.
`--elliptic-curve-type` accepts only `secp384r1` and `secp521r1`. Setting `--rsa-size` selects RSA
and requires at least 3072 bits. The command still validates any supplied curve. Reissue uses
the stored classical key setting. These options leave the post-quantum algorithms unchanged.

SecretsManager stores both certificates in one public record and both private keys in a separate
private record. Before receiving the upload, the manager checks that both keys match their
certificates and rejects the request if either signing certificate has expired.

With timestamping enabled, the manager also checks that the timestamp falls within the validity
periods of both signing certificates. Without timestamping, it does not check again after the
upload, so it can miss a certificate expiring during the transfer. The expiration sensors and the
`--days` cutoff for reissue use the classical certificate's expiration time.

Use `--authority-info --name NAME` on CodeSigningManager to retrieve the two roots. For manifest
verification with `NCryptography::fg_VerifyFiles`, pass the trusted `Certificate` in the classical
trust list and the trusted `PostQuantumCertificate` in `CVerifyOptions::m_PostQuantumTrustedCACertificates`.

By default the client writes a manifest and both signatures to `<input>.signature.json`.
Use `--stdout` to read the JSON directly. For one regular file, `--format detached` writes five files,
using the input path as the prefix. Set `--output` to change the JSON path or the detached file prefix.

The client compares expanded paths as case-sensitive strings. It rejects an output path that equals
the input path or starts with the input path followed by `/`. On a case-insensitive file system,
this check can miss paths that differ only in case.

| Suffix | Contents |
| --- | --- |
| `.sig` | Classical signature over the file bytes using SHA-512 |
| `.crt` | Classical signing certificate |
| `.tst` | RFC 3161 token for the classical signature |
| `.pq.sig` | ML-DSA-87 signature over a versioned message with the format and SHA-512 digests of the file, `.crt`, `.sig` and `.tst` |
| `.pq.crt` | ML-DSA-87 signing certificate |

The manager tries the URLs in `TimestampServers` in order. If unset, it tries DigiCert and then
Sectigo. An empty list disables timestamp requests and rules out detached signing. To verify a
manifest signed without a timestamp while still requiring both signatures, set `m_Flags` to
`EVerifyFlag::mc_RequirePostQuantum`. To supply trust anchors for timestamps, set the manager's
`TimestampTrustedCACertificates` to an array of PEM certificates as binary values or Base64 strings.

For an actor call, attach the upload subscription to the generator in `CCodeSigningManager::CSignFiles`.
Include the root name so the manager sees one top-level entry. Await the upload and call the returned
`m_fGetSignature` once. It returns the `NCryptography::fg_SignFiles` result with `AuthorityName` and
`CertificateName` added. Destroy the functor to release the signing session.
