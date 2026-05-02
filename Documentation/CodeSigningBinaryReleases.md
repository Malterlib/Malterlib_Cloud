# Code Signing Binary Releases

## Goal

Enable Malterlib binary releases to be signed and verified without giving build runners access to private signing keys.

Signing uses the existing `CodeSigningManager` infrastructure. Build runners request signatures through `MalterlibCloud --code-signing-manager-sign-files`; signing private keys stay on signing `CodeSigningManager` hosts and in `SecretsManager` backed storage.

## Current Branch State

Implemented pieces:

- `NCryptography::fg_SignFiles` signs a file or directory and returns signature JSON.
- `NCryptography::fg_VerifyFiles` verifies a file or directory against signature JSON and trusted CA certificates.
- Signature JSON contains a manifest, certificate, digest algorithm, signature, message length, and optional timestamp token.
- Timestamp support uses RFC 3161 TSA responses.
- `CCodeSigningManager` exposes distributed signing.
- `MalterlibCloud --code-signing-manager-sign-files` uploads files to a trusted `CodeSigningManager` and writes signature JSON.
- `CodeSigningManager` can create and manage certificate authorities and signing certificates through `SecretsManager`.
- An opt-in post-build hook in the Core build settings signs executable build outputs and declares the signature files as outputs.
- `MalterlibCloud --code-signing-manager-sign-files --format detached` writes the detached signature format that bootstrap verifies.
- Every signature of `CodeSigningManager` has a post-quantum signature, which `fg_VerifyFiles` requires by default, see Post-Quantum Signatures.

Missing pieces:

- Copying the signature files to the repositories and the release package.
- Bootstrap verification before installing downloaded binaries.
- Repository-configured signature verification.
- MTool build integration for a baked trusted CA bundle.
- Tests for the build, release, bootstrap, and repository signature-verification flow.

## Threat Model

The goal is that once a machine runs a `mib` that verifies the bootstrap package, nothing we didn't sign can get in through the binaries: that `mib` verifies the package before it runs anything from it, the verified `MTool` verifies the binary repositories, and each later `MTool` comes from a verified repository.

Trusted:

- The source checkout, including `mib`, the CA material in it, and the pins of the binary repositories in the `.MRepo` files. Whoever can change these can change what is verified.
- The signing `CodeSigningManager` hosts, the `SecretsManager` hosts and the CA keys.
- The binaries that are already in a checkout. They were verified when `update-repos` or a Git hook put them there, or are from before signing. `mib` therefore selects, runs and installs them without verifying them again.
- The user's own account, including `~/.Malterlib`. Malicious code that already ran there can replace anything, so files that are already installed are not verified again.

Partly trusted:

- Build runners. They can request signatures for what they build, but they never hold a key.

Not trusted:

- Release assets and their download.
- The contents of the binary repositories and their LFS storage.

What the design protects against:

| Threat | Protection |
| ------ | ---------- |
| A release asset or its download is replaced with something we didn't sign | `mib` verifies the package before it unpacks or runs the payload |
| Someone with write access to a binary repository, but not to the source, commits something we didn't sign, and the pin is updated to it or the repository is pulled by hand | Repository verification in `update-repos`, in the Git hooks, and in CI before a push |
| A file, link or policy change is used to get around the verification of a repository | Links have to be listed, the policy is signed, and its source is the release configuration |
| A signature that proves nothing is accepted, such as one with an empty timestamp | The verification policy below |
| Someone breaks the classical algorithms, with a quantum computer or a mathematical discovery, and forges a signature, certificate or timestamp | Every signature also has a post-quantum one, which verification requires, see Post-Quantum Signatures |

What it doesn't protect against, by choice:

- **A compromised build runner.** It can have anything signed that its permissions cover. A signature proves that a file came through our signing, not that the file is good.
- **A stolen signing certificate.** There is no revocation. The remedy is to replace the CA in `mib` and `MTool`.
- **A stolen post-quantum signing key together with a forged timestamp.** The timestamp services only sign with classical algorithms, so someone who has the key and can break those algorithms can date a signature back to when its certificate was valid. Without the key, a forged timestamp is of no use, since the post-quantum signature covers the timestamp.
- **A break of the classical algorithms on the connections to the signing manager and SecretsManager.** Hosts still identify themselves with classical keys there. Someone who can forge those can request signatures as a permitted client, or fetch the signing keys as the manager, and then gets both signatures made or both keys. The post-quantum signature protects the files that are already signed, and what verifies them. The connections need post-quantum authentication of their own, which is separate work for all distributed apps, and can be added when it is needed.
- **A break of the classical algorithms at a bootstrap on a machine that can't verify post-quantum signatures**, where `openssl` doesn't support the algorithms. That is macOS, whose LibreSSL doesn't, and Linux with an older OpenSSL. `mib` can only verify the classical signature there, see Bootstrap Verification.
- **Our own older files.** The signature of a file doesn't say where it belongs or which release it is from, so a commit in a binary repository can put an older signed file, or another signed file, in place of the right one. The same goes for an older signed policy, and for the known unsigned binaries in a commit without a manifest. The pin in the source still decides which commit is used.
- **An older signed bootstrap package on a new machine.** The package of a bootstrap version can be published again with a newer `MTool`, and `mib` can't tell which of them it got. It accepts an older one once, and the pinned binary repository then replaces it. A machine that already has an `MTool` keeps the newer one, since installing compares the build times of the executables.
- **Changes on the build server while it applies and signs a build artifact.** That is a compromised build runner.
- **Git operations by hand that run no hook.** Git runs none for `git reset --hard` or a merge that stops at a conflict, and ignores the managed hooks when `core.hooksPath` is set, which `update-repos` warns about. Hooks are extra protection. `update-repos` and CI verify regardless.

### Code and Releases From Before Signing

Commits of a binary repository from before its first signed manifest can still be checked out, and an `MTool` that verifies repositories checks them against the known hashes of the old binaries, see Known Unsigned Binaries. The rest of what was made before signing can't be protected by anything added now, and works as it always has:

- **Source checkouts whose `mib` predates the verification**, including old branches and tags. Their `mib` downloads and runs the bootstrap package without verifying it, also when the package is signed, and their `MTool` doesn't verify repositories. Running one is as safe as it was before signing. It also installs into the same `~/.Malterlib` as every other checkout of the user.
- **Published bootstrap packages without a signature.** They stay available for the checkouts that need them. A `mib` that verifies rejects them, so the signed package of its bootstrap version has to be published for every platform before that `mib` lands.
- **Bootstrap versions that are already installed** in `~/.Malterlib/bootstrap`. They are used as they are. One whose `MTool` predates the verification updates the repositories once without verifying them, and the newer `MTool` from the repository then replaces it. The newer `MTool` then also updates the installed one, see Verification in Git Hooks. With `MalterlibUseGlobalBinaries=true`, `mib` keeps starting the installed one, so that happens only once `mib` has run without that setting.

## Post-Quantum Signatures

A large quantum computer breaks every classical signature algorithm, so that anyone could sign as us. A mathematical discovery can also break them: in December 2026 the US agencies asked for a faster migration because of new ones. NIST deprecates P-384 and P-521 after 2028, and from 2033 only allows them for new signatures as one part of a dual signature with an approved algorithm, which the two chains are. A signature can't be recorded now and broken later, as encryption can. But an `MTool` only trusts the roots that are built into it, so the roots have to be there long before they are needed. Each signature is therefore made with two independent chains, and verification requires both. A break of the signature algorithms of either one alone doesn't let anyone forge a signature. Both rely on SHA-512 for the content, as the package-bound JSON does for its files, so a break of SHA-512 would affect both.

| | Classical chain | Post-quantum chain |
| --- | --------------- | ------------------ |
| Root | secp521r1 | SLH-DSA-SHAKE-256f |
| Signing certificate | secp521r1 | ML-DSA-87 |
| Signature | ECDSA with SHA-512 | ML-DSA-87 |

All of these are at the 256-bit level (NIST category 5 for the post-quantum ones). The root is built into every `MTool` and is the hardest part to replace, so it uses SLH-DSA, which only relies on a hash function. If ML-DSA is broken, the root can issue signing certificates of another type to an `MTool` that supports it. LMS and XMSS also only rely on a hash function, but a key must never sign twice with the same state, which can't be guaranteed for a key that several `SecretsManager` hosts and backups have. SLH-DSA is approved by NIST, but isn't in CNSA 2.0, the list for US national security systems. A release for those would need an ML-DSA-87 root.

### Order of Signing

1. The classical signature of the content.
2. The RFC 3161 timestamp of the classical signature.
3. The post-quantum signature of the content, the classical certificate and signature, and the timestamp token.

There is no public timestamp service that signs with a post-quantum algorithm (searched in December 2026). Making the post-quantum signature last protects the timestamp with it: a token can't be replaced without the post-quantum key.

`fg_SignFiles` rejects a token whose time differs more than 10 minutes from its own clock, before it makes the post-quantum signature. Otherwise it could confirm a forged token with an older date that was sent in the response of a timestamp service.

The token proves when the classical signature existed, not when the post-quantum one was made, which is always later. The post-quantum signing certificate is checked at the time of the token as well, since `CodeSigningManager` issues both certificates together and makes both signatures in one request. `fg_SignFiles` fails when the time of the token is outside the validity of either certificate, so an upload that outlasts a certificate doesn't result in a signature that verification rejects.

### Signed Message

The ML-DSA signature is a pure ML-DSA-87 signature, with an empty context, of a short text with lower case hexadecimal SHA-512 digests. Every line ends with a line feed:

```text
Malterlib post-quantum code signature 1
Format: Manifest
Content: <digest of the bytes that the classical signature signs>
Certificate: <digest of the classical signing certificate, as stored>
Signature: <digest of the classical signature>
TimestampToken: <digest of the timestamp token, or none>
```

`Format` is `Manifest` or `Detached`. A shell script can make the same text, so `openssl` can verify the signature of the detached format. The first line keeps an ML-DSA key from being used for something else by mistake, and changes if the text ever has to.

### Signature Files

The signature JSON gets one more member:

```text
PostQuantum: {
	Signature: <binary>
	Certificate: <binary>        the ML-DSA-87 signing certificate, PEM encoded, or
	CertificateDigest: <binary>  its SHA-512 digest
}
```

The signature of an SLH-DSA-SHAKE-256f root is about 50 KB, and is part of each signing certificate. `CodeSigningManager` always returns the whole certificate. The signature files that a build makes have the whole certificate too, so that each of them is complete while it is copied between machines. A repository with many signed files stores each certificate once, in `.certificates/<name>.crt`, and its signature files have the digest instead. The name is the first 32 hexadecimal digits of the digest, in lower case, since the whole digest would make paths too long for Windows. The flow that applies a build artifact to a repository makes that replacement with `NCryptography::fg_ExtractPostQuantumCertificate`, and adds the certificates to the repository together with the signature files. The flow never writes or removes anything through a link: it fails when `.certificates`, an entry in it, a signature file that it would change or a directory on the way to one is a link. It never changes or removes signature files inside a signed directory, since the signature of the directory covers them. Elsewhere it also removes the certificates that no signature file refers to any more. A signature uses the certificate whose content has the whole digest. The digest only finds the certificate. Its chain is always verified.

The signature of the policy manifest always has the whole certificate, so that it can be verified before anything else in the repository is read. Verification rejects a manifest signature with a digest.

The detached format gets two more files: `.pq.sig` with the raw ML-DSA signature and `.pq.crt` with the PEM encoded certificate.

### Roots

A root certificate that signs itself with SLH-DSA-SHAKE-256f is about 68 KB as PEM, which is too large for the `mib` script. The signature of a root proves nothing, so the post-quantum root is an unsigned certificate (RFC 9925), which is about 400 bytes. BoringSSL makes them with `X509_set_unsigned`. OpenSSL accepts one as a trusted root with `-partial_chain`, which was tried with OpenSSL 3.5.4 and 4.1.1. The certificates that it issues must have another serial number than the root, as OpenSSL 4.1.1 otherwise doesn't find the root. `CodeSigningManager` gives them random ones that differ from the root's.

The roots of the two chains are separate lists everywhere. A classical root is never accepted for the post-quantum chain. `MTool` and `release-package` don't accept a post-quantum root for the classical chain either, since they only allow secp521r1 there.

### CodeSigningManager

An authority always has both roots, and a signing certificate always has both certificates, with the same name and permissions. They are issued right after each other for the same number of days, so their validity only differs by the time that takes. They are created, renewed, synchronized and deleted together, since the post-quantum certificate and private key are stored in the same secrets as the classical ones, as `PostQuantumCertificate` and `PostQuantumPrivateKey`. The key type options only select the classical type. The post-quantum types can't be selected.

`--authority-info` shows both roots, which is what a verifier has to trust.

The manager sends the private keys to SecretsManager when it creates them, and fetches them when it needs them. Connections with systems that lack ML-KEM-1024 use elliptic curves for the key exchange, so someone who records them can get the keys when elliptic curves are broken. The same goes for the key of the database of SecretsManager, which it gets from KeyManager, and for a password that unlocks KeyManager from another machine. The release keys therefore get a KeyManager, a SecretsManager and a `CodeSigningManager` of their own, which are set up from scratch, with new databases, keys and passwords, after all production systems have moved to post-quantum cryptography, with builds that only allow that (Mal-183). Signing doesn't go to production before then, so nothing in the code has to refuse classical connections in the meantime. Timestamp requests go to public services over HTTP and aren't affected, as they only contain a hash. They only trust each other as managers, since a `CodeSigningManager` stores its keys on every SecretsManager that it trusts. `TimestampTrustedCACertificates` of that `CodeSigningManager` has the same timestamp roots as `mib` and `MTool`, so it tries the next timestamp service instead of signing with a token that they reject. The release roots and signing certificates are only created there.

A stored authority or signing certificate that lacks the post-quantum part is skipped with a warning in the log when it is loaded, like any other incomplete secret. If a complete one was loaded before, the manager keeps its certificates until it restarts, but it fetches both private keys for each signature and can't sign without them. No release has stored one without it, and no client or manager without post-quantum signatures is in use, so there is nothing to migrate.

### Verification

`NCryptography::fg_VerifyFiles` requires the post-quantum signature by default, in the same way as the timestamp: `EVerifyFlag::mc_RequirePostQuantum` is one of the default flags. `CVerifyOptions` has the trusted post-quantum roots and the certificates that digests can refer to. `fg_SignFiles` and `fg_VerifyFiles` are not in a release yet, so the default can change. A caller that only has a classical signature passes `EVerifyFlag::mc_RequireTimestamp`. Verification fails when:

- the post-quantum signature is required and is missing, or no post-quantum root is given,
- the signature has a post-quantum part and any of it is invalid, also when it isn't required. When no post-quantum root is given and it isn't required, the part is ignored, as it can't be verified,
- the root isn't SLH-DSA-SHAKE-256f, or the signing certificate isn't an ML-DSA-87 certificate that the root issued directly and whose key usage extensions explicitly allow code signing.

`CVerifyOptions` also has the key types that the classical chain may use, and `EVerifyFlag::mc_RequireKeyUsage` requires that its signing certificate has the key usage extensions too. `MTool` and `release-package` only allow secp521r1, require the extensions, and reject a manifest signature with a `DigestAlgorithm` other than SHA512. The detached format is always verified with SHA-512 and has no such field.

`MTool`, `release-package` and the Git hooks always verify both chains. `mib` verifies the post-quantum chain when `openssl` supports it.

## Architecture

Build runners do not hold private keys.

Normal signing flow:

```text
BuildRunner
  -> build system post-build/staging script
  -> MalterlibCloud --code-signing-manager-sign-files
  -> signing CodeSigningManager
  -> SecretsManager
```

Build-server signing flow:

```text
BuildRunner
  -> MTool BuildServerTool Tool=MalterlibCloud
  -> MalterlibCloud --code-signing-manager-sign-files
  -> signing CodeSigningManager
  -> SecretsManager
```

This follows the existing `MalterlibCloud_CloudClientCommand` and `MTool BuildServerTool Tool=MalterlibCloud` pattern used for version uploads.

## Build-Time Signing

Files should be signed directly when the build system produces or stages them, before release-package upload.

For each trusted binary output:

- Build the file normally.
- Run `MalterlibCloud --code-signing-manager-sign-files`.
- Write an adjacent signature file named `<file>.signature.json`.
- Treat the original file and signature JSON as build outputs.

Example command shape:

```bash
MalterlibCloud --code-signing-manager-sign-files \
	--input "<file>" \
	--output "<file>.signature.json" \
	--authority "<authority>" \
	--signing-cert "<signing-cert>"
```

Build-server command shape:

```bash
MTool BuildServerTool Tool=MalterlibCloud \
	--code-signing-manager-sign-files \
	--input "<file>" \
	--output "<file>.signature.json" \
	--authority "<authority>" \
	--signing-cert "<signing-cert>"
```

No `--sign-executable` alias is needed. `--code-signing-manager-sign-files` is the command surface for this work.

## Build-System Properties

The signing command properties live in the Core module build settings
(`Malterlib/Core/Build/Shared_CodeSigning.MSettings`), not in the optional Cloud
module. This keeps build-output signing available even when the Cloud module is
not part of the build. Core only references the build-server machinery it
already owns (`MalterlibBuildServerCommandPrefix`, `MalterlibBuildServerBuild`)
and does not depend on any Cloud property.

The signing executable itself (`MalterlibCloud`) is provided by the Cloud
module. When the Cloud module is present it bridges its local client executable
into the Core property for local-debug signing, but the build integration does
not require the Cloud module to be present.

These properties are parallel to the current Cloud version-upload command
properties.

Core shape (`Malterlib/Core/Build/Shared_CodeSigning.MSettings`):

```malterlib-build
Property
{
	MalterlibCodeSigning_Executable: string?
	MalterlibCodeSigning_ToolName: string? = "MalterlibCloud"

	MalterlibCodeSigning_Command: string = "false"
	MalterlibCodeSigning_Command MalterlibCodeSigning_Executable
	{
		!MalterlibCodeSigning_Executable undefined
	}
	MalterlibCodeSigning_Command `@(MalterlibBuildServerCommandPrefix)MTool BuildServerTool Tool=@(MalterlibCodeSigning_ToolName)`
	{
		&
		{
			MalterlibBuildServerBuild true
			!MalterlibCodeSigning_ToolName undefined
		}
	}
}
```

Cloud module bridge (`Malterlib/Cloud/Malterlib_Cloud.MHeader`), only for
local-debug signing through the Cloud client executable:

```malterlib-build
MalterlibCodeSigning_Executable MalterlibCloud_CloudClientExecutable
{
	!MalterlibCloud_CloudClientExecutable undefined
}
```

## Build-Output Signing Hook

`Shared_CodeSigning.MSettings` also provides the per-target opt-in and the
post-build recipe that invokes `--code-signing-manager-sign-files`:

- `MalterlibCodeSigning_SignOutputs: bool = false` — opt-in, settable globally
  through `UserSettings.MSettings` or per-target in an MHeader.
- `MalterlibCodeSigning_Host` / `MalterlibCodeSigning_Authority` /
  `MalterlibCodeSigning_SigningCert` — optional `string?` selection forwarded to
  the command.

These carry `User(Code Signing Debug)` annotations, so they are surfaced in the
generated `UserSettings.MSettings` under the "Code Signing Debug" section
alongside the local `MalterlibCodeSigning_Executable` override.
- `MalterlibCodeSigning_Files: [string]` — files to sign; defaults to the
  OS-signed final module (`MalterlibFinalModuleDestination`) for executables.
- `MalterlibCodeSigning_Contents` — the assembled script, undefined unless the
  target opts in and has files, so other targets get no hook.
- `MalterlibCodeSigning_SignatureFiles` — the signature files the script writes.
  `Shared_Target.MSettings` declares them in `PostBuildScriptOutputs`, so a deleted
  signature is created again, and the step that deploys them can depend on them.
  Signing is only supported in builds with the Ninja and Xcode generators. Visual
  Studio is only used for development, so don't enable signing there.

Malterlib signing is applied **on top of** OS code signing, so the hook is
placed after the OS signing tools (codesign / signtool / notarization) rather
than in `MalterlibPostBuildScript_Last`. `Shared_Target.MSettings` adds a single
line after the OS sign blocks and `MalterlibPostBuildScript_Signed`:

```malterlib-build
PostBuildScript =+ MalterlibCodeSigning_Contents
{
	!MalterlibCodeSigning_Contents undefined
}
```

For each file this emits, next to the OS-signed binary:

```bash
MalterlibCloud --code-signing-manager-sign-files \
	--input "<file>" \
	--output "<file>.signature.json"
```

with `--host` / `--authority` / `--signing-cert` appended when configured. The
signed file's inputs are added to `MalterlibPostBuildScriptInputs` so the step
re-runs when the binary changes.

The generated `PostBuild.sh` for an opted-in executable confirms the ordering:
`codesign … Deployed/MTool` (OS sign) is immediately followed by
`MalterlibCloud --code-signing-manager-sign-files --input … Deployed/MTool
--output … Deployed/MTool.signature.json` (Malterlib sign), then `PostCopy`.

Note: the signature is currently written next to the binary in the build output
(`Deployed/`) but `PostCopy` does not yet copy it to the repository/release
location — wiring the `.signature.json` into deploy/copyback is the next step.
`PostCopy` and the upload to the build server (`MalterlibBuildServerPutSources`) run
in the same script that writes the signature, so the signature has to be marked
`NoInput` in the sources of both. Otherwise the signature is both an input and an output of the
script, which Ninja reports as a dependency cycle.

## Trusted CAs

Trusted CA roots used for repository verification should be built into `MTool`, not supplied by the repository being verified. The MTool build should declare a list of trusted CA certificate paths in the DSL and embed those certificate contents into the `MTool` executable as part of the build, using the existing embedded-file mechanism used by `Malterlib_Tool_MTool`. Runtime verification uses the embedded certificate contents, not the build-time file paths.

Bootstrap verification is the exception because `MTool` does not exist yet. The `Malterlib/Core/mib` script should manually contain the trusted bootstrap CA material needed to verify the downloaded bootstrap package. That manually embedded CA set is a copy of the root files in `Malterlib/Core/Certificates`, which `release-package` verifies packages with before they are published, and a test checks that they are the same. `mib` uses it only for bootstrap verification before the downloaded `MTool` is trusted.

Proposed MTool build properties:

```malterlib-build
Property
{
	MToolTrustedSignatureCAs: [string] = []
	MToolTrustedPostQuantumCAs: [string] = []
	MToolTrustedTimestampCAs: [string] = []
}

%Target "Malterlib_Tool_MTool"
{
	Property
	{
		MToolTrustedSignatureCAs =+ [`@(Builtin.BasePathAbsolute)/Malterlib/Core/Certificates/MalterlibReleaseCA.crt`]
		MToolTrustedPostQuantumCAs =+ [`@(Builtin.BasePathAbsolute)/Malterlib/Core/Certificates/MalterlibReleaseCA.pq.crt`]
		MToolTrustedTimestampCAs =+ [`@(Builtin.BasePathAbsolute)/Malterlib/Core/Certificates/TimestampDigiCert.crt`, `@(Builtin.BasePathAbsolute)/Malterlib/Core/Certificates/TimestampSectigo.crt`]
	}
}
```

At runtime, `mib repo-verify-signatures --root` should trust:

- CA certificates baked into the running `MTool` binary.
- User-added CA certificates in `~/.Malterlib/TrustedRoots/Signature` and `~/.Malterlib/TrustedRoots/PostQuantum`.

Repository DSL, the signed repository manifest, and the Git-common-dir verification state must not define trusted CA paths. Trust roots come from the verifier binary and the user's local trust store.

Timestamps are signed by the timestamp services, not by us, so their roots are a separate list, `MToolTrustedTimestampCAs`, embedded in `MTool` the same way. The default services of `CodeSigningManager` are DigiCert and Sectigo. A release CA is never accepted for a timestamp, and a timestamp root is never accepted for a signing certificate. `MTool` must always pass its timestamp roots to `NCryptography::fg_VerifyFiles`, which uses the certificates of the system when the list is empty, so the build of `MTool` fails when the list is empty. It also fails when only one of the lists of release and post-quantum roots is empty. Those two are empty until the release authority has been created, and verification fails until then. Each listed file has exactly one certificate, since only the first one of a file is loaded. `Malterlib/Core/mib` contains all three lists as well.

A user who adds an authority of their own adds both of its roots, since repository verification requires both chains for every signature.

The bootstrap `mib` script should not load user-added CAs for initial bootstrap verification. User-added CAs are a post-bootstrap `MTool` trust extension for repository verification.

## BuildServerTool Output Copyback

`MTool BuildServerTool` already uploads file and directory arguments, runs the named tool on the build server, and copies back uploaded arguments reported as changed by the remote tool.

Signing creates a new output file (`<file>.signature.json`), so the build-server path must ensure that output is copied back.

Preferred implementation:

- Extend `BuildServerTool` with explicit output-file support.
- Upload only required inputs.
- After the tool runs, download declared output files from the build server.

Output-file support needs a new `MTool`. Use it if signing needs a new `MTool` for another reason. Otherwise this works with the existing one:

- Create an empty signature file in a temporary location before invoking `BuildServerTool`.
- Pass it as a tracked argument, let the remote `MalterlibCloud` overwrite it, and rely on changed-file copyback.
- Move it to `<file>.signature.json` only after signing succeeded and the file is not empty. When signing fails, the declared output is then missing and the step runs again.

The preferred implementation is safer and less surprising for future tools that create outputs remotely.

## Release Package Layout

The release package should include what `mib` needs to verify it inside `MTool.tar.gz`: a bootstrap package-bound JSON file, and the detached signature of that file. The package-bound JSON has the digest of every other file in the package, so it is the only file whose signature bootstrap has to verify. The adjacent `<file>.signature.json` files of the binaries stay in the repository, where `MTool` uses them.

`MTool` build artifacts go into the `Binaries/Malterlib` repository first, and the release package is generated from that repository state. The release-package generation step must not require signing keys. `MToolBootstrapPackage.bound.json` and its signature files must already be present in the repository before the package is generated.

One list per platform names the payload of the package, in `Malterlib_Core_RepositoryBinary.MHeader` where `ReleasePackage.Packages.Files` has it today. The generation of the package-bound JSON and the release package both use that list, so they can't disagree, and `mib` gets it from the signed package-bound JSON.

`mib` is an alias/symlink to `MTool`, not a separately signed executable. The package-bound JSON records expected aliases separately from regular files.

The bootstrap package-bound JSON is separate from repository `.manifest.json`. Repository `.manifest.json` files stay in repositories only and describe repository signature policy. The flow that applies the MTool build artifacts to the repository first verifies those of the repository files that will be packaged against the signed policy and their own signatures, except `LICENSE`, which is a text file that the license check generates and the policy excludes. It then generates the bootstrap package-bound JSON from all the files, including `LICENSE`, has it signed, and adds it and its signature files to the repository. The later release-package step only verifies and archives those repository files. Without the first check, a file that the build artifact doesn't replace, such as `bsdtar` or `zstd`, would get into the signed package without anyone having verified it.

Example package contents:

```text
macOS                                   Linux                                   Windows
MToolBootstrapPackage.bound.json        MToolBootstrapPackage.bound.json        MToolBootstrapPackage.bound.json
MToolBootstrapPackage.bound.json.sig    MToolBootstrapPackage.bound.json.sig    MToolBootstrapPackage.bound.json.sig
MToolBootstrapPackage.bound.json.crt    MToolBootstrapPackage.bound.json.crt    MToolBootstrapPackage.bound.json.crt
MToolBootstrapPackage.bound.json.tst    MToolBootstrapPackage.bound.json.tst    MToolBootstrapPackage.bound.json.tst
MToolBootstrapPackage.bound.json.pq.sig MToolBootstrapPackage.bound.json.pq.sig MToolBootstrapPackage.bound.json.pq.sig
MToolBootstrapPackage.bound.json.pq.crt MToolBootstrapPackage.bound.json.pq.crt MToolBootstrapPackage.bound.json.pq.crt
Bootstrap.version                       Bootstrap.version                       Bootstrap.version
MTool                                   MTool                                   MTool.exe
mib                                     mib                                     mib.exe
bsdtar                                  bsdtar                                  bsdtar.exe
zstd                                    zstd                                    zstd.exe
MalterlibHelper                         MalterlibHelper
MalterlibOverrideMalloc.dylib
LICENSE                                 LICENSE                                 LICENSE
```

The package-bound JSON contains the bootstrap version, platform, architecture, the path and SHA-512 digest of every regular file in the package except itself and its signature files, and the path and target of every alias. Bootstrap must reject a package whose package-bound JSON does not match the requested `bootstrap/<version>` asset, host platform and host architecture, or whose files are not exactly the listed ones. The content of `Bootstrap.version` must be that same bootstrap version, since the installer uses it as the name of the directory. An `MTool` that installs from a repository checks it against the bootstrap version that is built into it. This prevents files from being mixed between packages. It does not tell packages of the same bootstrap version apart, see Threat Model.

### Detached Signature Format

`NCryptography::fg_SignFiles` signs the length and bytes of each file followed by the serialized manifest, and stores the result in EJSON. A shell script can't rebuild that byte stream reliably, so the package-bound JSON uses a format of its own that OpenSSL verifies directly:

- `.sig`: the signature of the exact bytes of the package-bound JSON with SHA-512, DER encoded for EC keys.
- `.crt`: the signing certificate, PEM encoded.
- `.tst`: the RFC 3161 timestamp token of the bytes of the `.sig` file, DER encoded.
- `.pq.sig`: the ML-DSA-87 signature of the text in Signed Message, whose digests are of the package-bound JSON and of the exact bytes of the `.crt`, `.sig` and `.tst` files.
- `.pq.crt`: the ML-DSA-87 signing certificate, PEM encoded.

`CodeSigningManager` has to produce this format, since the key never leaves it. `CCodeSigningManager::CSignFiles` selects the format, and `--code-signing-manager-sign-files --format detached` writes the five files. The detached format takes exactly one regular file and fails when no timestamp can be obtained.

### Release Package Checks

`release-package` replaces an asset that is already published, so it must check the new package before it deletes the old one. With public certificates only, and trusting only the CAs embedded in `Malterlib/Core/mib` and not the user's own, it must verify both signatures of the package-bound JSON, that its bootstrap version, platform and architecture and the content of `Bootstrap.version` are the ones being released, and that the files and aliases to be archived are exactly the ones in it. The check is made on the finished archive that is uploaded, not on the files it is made from. A partly applied build artifact then fails here instead of when users bootstrap.

## Bootstrap Verification

Bootstrap must not extract directly into the final bootstrap directory. `mib` uses a bootstrap version when its directory in `~/.Malterlib/bootstrap` contains `Bootstrap.version` and `MTool`, so that directory must only ever get its files complete and verified. A directory without one of them was left by an interrupted bootstrap of an older `mib`, and is replaced.

Required flow:

```text
download MTool.tar.gz
list the archive entries and reject unsafe entry types or paths
extract only the package-bound JSON and its .sig, .crt, .tst, .pq.sig and .pq.crt files into a fresh temporary directory
verify the signature of the timestamp token, and that it is for the bytes of the .sig file, and read its time
verify the certificate of the timestamp service at that time with the timestamp roots in mib, and that it is for timestamps
verify the signing certificate at that time with the release CAs in mib, that its extensions allow digital signatures and code signing, and that its key is secp521r1
verify the .sig file over the package-bound JSON with the key of the signing certificate
if openssl is OpenSSL 3.5 or later, which supports ML-DSA-87 and SLH-DSA-SHAKE-256f:
	verify the post-quantum signing certificate at that time with the post-quantum roots in mib, that its extensions allow digital signatures and code signing, and that its key is ML-DSA-87
	verify the .pq.sig file over the text in Signed Message with the key of that certificate
verify the bootstrap version, platform and architecture in the package-bound JSON
verify that the remaining archive entries are exactly the files and aliases in the package-bound JSON
extract the remaining entries into the fresh temporary directory, without the file times, owners, ACLs and extended attributes of the archive
verify the SHA-512 digest of every file and the target of every alias
set the permissions of the files, executable for everything but LICENSE and Bootstrap.version
remove an incomplete ~/.Malterlib/bootstrap/<version>
remove the package-bound JSON and its signature files from the temporary directory
move the temporary directory to ~/.Malterlib/bootstrap/<version>
run the installed tool
```

Every failed or impossible step ends the bootstrap with an error, before anything from the package has run. The temporary directory is created in `~/.Malterlib/bootstrap`, so the last move is a rename. The files that `mib` makes for `openssl`, such as public keys and the signed text, go in another temporary directory, so they are never installed.

Extraction security requirements:

- Extract only to a fresh temporary directory.
- Before verifying the package-bound JSON, extract only it and its signature files, as regular files.
- Before extracting remaining entries, reject anything except the regular files and aliases/symlinks listed in the verified package-bound JSON, plus directories required to contain those entries.
- Reject absolute paths and `..` path traversal.
- Reject unsafe symlinks. Only the exact expected alias entries from the signed package-bound JSON are allowed, such as `mib -> MTool` or `mib.exe -> MTool.exe`.
- Reject hardlinks.
- Reject device nodes, FIFOs, sockets, and other special entries.
- Do not execute anything from the extracted archive before verification succeeds.

The file times of the archive are not signed, so they are not kept.

First-bootstrap trust is rooted in the CA material manually baked into `Malterlib/Core/mib`. A downloaded `MTool` must never verify itself before it is trusted.

The manually embedded bootstrap CA material should be intentionally small and updated only through source changes to the script. Older branches keep the old CA and download the package of their bootstrap version, so a package that needs a new CA also needs a new bootstrap version. A newer `MTool` keeps trusting the earlier CAs and timestamp roots, since it also verifies older branches. One is only removed on purpose, such as when its key has leaked. The packages of the new version are published for every platform first, and the script with the new CA and the new bootstrap version lands after.

Bootstrap verification is implemented directly in the `mib` shell script with platform-default tools plus OpenSSL. The commands have to work with the LibreSSL that macOS includes as well as with OpenSSL, and Git Bash on Windows is assumed to include `openssl`. The script must fail with a clear error if `openssl` is missing or does not support the required commands, and never fall back to an unverified bootstrap. `openssl` must trust only the CAs that `mib` gives it. OpenSSL also trusts the default CA directory of the system when it gets a `-CAfile`, so `mib` sets `SSL_CERT_DIR` to an empty directory and `SSL_CERT_FILE` to an empty file for every call. These commands verify the detached format:

```bash
# The signature of the timestamp token, and the certificate it was made with
openssl cms -verify -inform DER -in "$Binding.tst" -noverify -binary -signer "$TimestampCertificate" -out "$TimestampContent"
openssl pkcs7 -inform DER -in "$Binding.tst" -print_certs -out "$TimestampChain"
# Prints the hash algorithm and the hash that the token is for, and its time
openssl ts -reply -token_in -in "$Binding.tst" -text
openssl dgst -sha512 "$Binding.sig" # Has to be the hash in the token
openssl verify -attime "$TimestampEpoch" -purpose timestampsign -CAfile "$TimestampCAs" -untrusted "$TimestampChain" "$TimestampCertificate"

# The signing certificate and the signature of the package-bound JSON
openssl verify -attime "$TimestampEpoch" -CAfile "$ReleaseCAs" "$Binding.crt"
openssl x509 -in "$Binding.crt" -noout -text # Has the key usage "Digital Signature", the extended key usage "Code Signing" and "ASN1 OID: secp521r1"
openssl x509 -in "$Binding.crt" -noout -pubkey > "$PublicKey"
openssl dgst -sha512 -verify "$PublicKey" -signature "$Binding.sig" "$Binding"

# The post-quantum signature, when the first command prints OpenSSL 3.5 or later
openssl version
openssl verify -partial_chain -attime "$TimestampEpoch" -CAfile "$PostQuantumCAs" "$Binding.pq.crt"
openssl x509 -in "$Binding.pq.crt" -noout -text # Has the key usage "Digital Signature", the extended key usage "Code Signing" and "Public Key Algorithm: ML-DSA-87"
openssl x509 -in "$Binding.pq.crt" -noout -pubkey > "$PostQuantumPublicKey"
openssl pkeyutl -verify -rawin -in "$SignedMessage" -sigfile "$Binding.pq.sig" -pubin -inkey "$PostQuantumPublicKey"
```

The certificates in `$ReleaseCAs` and `$PostQuantumCAs` are part of `mib`, so it doesn't check their key types when it runs. A test checks them instead. `openssl verify` gets no other certificates, so the signing certificate can only be issued directly by one of them.

Whether `mib` verifies the post-quantum signature depends only on the `openssl` of the machine, never on the package, so a package can't turn it off. With OpenSSL 3.5 or later, which Git for Windows includes, a post-quantum signature that can't be verified ends the bootstrap, whatever the reason. With an earlier OpenSSL, such as the 3.0 of Ubuntu 24.04 and Debian 12, and with LibreSSL, which macOS includes, `mib` only verifies the classical signature, and says so. That has to change before the end of 2028, when P-521 is deprecated: `mib` then needs a verifier of its own for the platforms whose `openssl` still lacks the algorithms. When `mib` can't read the version, the bootstrap ends with an error. A package without the two post-quantum files is always rejected.

`openssl ts -verify` can't be used. The LibreSSL of macOS has no option to check the certificate of the timestamp service at the time of the timestamp, and it rejects valid timestamps of both DigiCert and Sectigo. The commands above were tried with LibreSSL 3.3.6 and OpenSSL 4.1.1, with timestamps of both services and with an expired timestamp certificate. With a secp521r1 chain and a timestamp of DigiCert, they were also tried with the OpenSSL 3.5.4 of Git Bash on Windows, and with the OpenSSL 3.0 of Ubuntu 22.04, Ubuntu 24.04 and Debian 12. Container images of those don't include `openssl`.

`MTool` also requires the `SigningCertificate` attribute of the token to name the certificate of the timestamp service. `mib` doesn't check that: it verifies the chain of the same certificate that verified the signature of the token, so the attribute adds nothing here.

A timestamp is always required here. Both certificates are checked at the time of the token, so a package stays valid after they have expired.

The package-bound JSON is only parsed after its signature is verified. Its generator writes a fixed layout with one file or alias per line, and `mib` rejects a line that doesn't have that layout instead of parsing JSON in general.

`update-repos` must verify the `Binaries/Malterlib` repository with the `MTool` that is already running before it installs, copies or runs anything from the repository.

## Repository Signature Verification

Files downloaded from repositories with signature verification enabled must be verified after Git and LFS materialize them.

This is separate from LFS object hashing. LFS verifies content integrity for an object ID, while code signing verifies publisher authenticity and timestamped validity.

Repository signature policy generation should be configured as a repository DSL object, following the same style as `Repository.License`.

Proposed repository type and property shape:

```malterlib-build
Type
{
	CSignatureVerificationAlias: {
		Path: string
		, Target: string
	}

	CSignatureVerificationConfig: {
		Include: [string] = ["*"]
		, Exclude: [string] = ["*.signature.json"]
		, Aliases: [type(CSignatureVerificationAlias)] = []
		, RequireTimestamp: bool = true
		, ProposedManifestPath: string = ".manifest.proposed.json"
		, ManifestPath: string = ".manifest.json"
		, SignatureSuffix: string = ".signature.json"
	}
}

Repository
{
	SignatureVerification: type(CSignatureVerificationConfig)?
}
```

`Include` and `Exclude` are wildcard lists used to generate the proposed repository signature policy. Once the policy is signed, the committed signed `ManifestPath` is the authoritative policy. Signature files themselves should be excluded so the verifier does not require signatures for signatures. `ProposedManifestPath`, `ManifestPath`, `ManifestPath + SignatureSuffix`, and links are always excluded from regular-file signature verification even if an `Include` wildcard would match them. The verifier locates `ManifestPath` and `ManifestPath + SignatureSuffix` from trusted local state or evaluated repository config before the manifest is trusted; only the wildcard and alias policy comes from the signed manifest during verification.

The `.certificates` directory in the root of the repository has the post-quantum signing certificates that the signature files refer to. The name is fixed, so the flow that writes it and the verification always agree. Its files are excluded from regular-file signature verification. Each has to be a regular file whose name is the first 32 hexadecimal digits of the SHA-512 digest of its content followed by `.crt`, and which has exactly one PEM encoded ML-DSA-87 certificate and no other data. Anything else in the directory fails verification, so it can't be used to bring in other files. The issuer and validity of a certificate are only checked for the signatures that refer to it, at the time of their timestamps. One that no signature refers to is not an error, whoever issued it, since a commit can remove the last file that used it. Manifest paths and aliases can't be in `.certificates`, which the evaluation of the config checks.

`Aliases` lists every symlink the repository may contain, with the exact target that is stored in the link. The signed manifest's alias list is the authoritative policy, and aliases are verified as metadata rather than as separately signed regular files:

- A symlink that is not listed fails verification, wherever it is in the repository, also when it matches `Exclude`. The same goes for junctions and other reparse points on Windows.
- A listed symlink must have the listed target, and the target must be a regular file in the same repository that has a verified signature.
- A listed alias that the repository doesn't have is not an error, so one list can cover the architectures of a platform.

The repository-root manifest is a signed verification policy, not an expanded file-list or digest manifest. It therefore doesn't tie a signed file to its path or release, which Threat Model accepts. It should contain the wildcard policy directly, including at least repository identity, `Include`, `Exclude`, `Aliases`, `RequireTimestamp`, and `SignatureSuffix`. This avoids a circular dependency because the manifest contains only policy wildcards/settings, not hashes of files that are being signed.

Manifest flow:

- `update-repos` generates the policy from the evaluated repository DSL and writes it to `ProposedManifestPath`. When the policy of the source differs from the one committed in the pinned repository, the file shows up as a local change of the repository. That is intended: it shows everyone that the policy and the binaries don't match until the new proposal is committed.
- The proposed manifest is committed, so a policy change can be reviewed as a normal diff before anything is signed. It is not trusted for verification.
- When the build server applies the build artifact to the repository, it generates the policy again from the source it builds, and compares it with the committed proposed manifest. If they differ, or the proposed manifest is missing, it fails with an error that shows the difference and signs nothing.
- If they are the same, it writes the committed content that it compared, not the file in the worktree, to `ManifestPath` and has it signed. What is signed is then what was reviewed, and an edited or outdated proposal can't be signed.
- `ManifestPath` and `ManifestPath + SignatureSuffix` are committed together with the binaries.
- Verification uses only the signed `ManifestPath`, never the proposed manifest.

The manifest is not trusted by itself; `ManifestPath + SignatureSuffix` must exist and must verify against CAs trusted by the running `MTool`. After the manifest signature is trusted, verification must compare the signed manifest's repository identity with the Git-common-dir state so a manifest signed for a different repository cannot be replayed. It must then expand the signed wildcard policy against the checked-out repository, verify each in-scope regular file with its adjacent signature file, and verify configured aliases as metadata.

Hook/post-checkout verification must allow older signed repository policies so users can checkout old branches with older file lists. It should not reject a manifest solely because it differs from the policy that the DSL of another branch generates. Policy is whatever signed `ManifestPath` is committed in the checked-out repository state.

Verification state must be stored outside the worktree so a checkout cannot bypass verification by deleting `ManifestPath`. When a repository has `SignatureVerification` configured, `update-repos` writes a state file under the repository's Git common directory, for example `<git-common-dir>/malterlib/signature-verification-state.json`, before mutating the checkout. The state file is local metadata, not committed repository content.

Enabling `SignatureVerification` means the repository must fail closed if `ManifestPath` or `ManifestPath + SignatureSuffix` is missing, except when the repository contains only known unsigned binaries as described below. That also covers a repository until its first signed manifest is committed.

The common-dir state should include enough local metadata to require verification without trusting the worktree, including repository identity, `ManifestPath`, `ProposedManifestPath`, `SignatureSuffix`, and the trusted verifier path. It must not contain the include/exclude/alias verification policy. The signed manifest remains the source of the wildcard and alias policy after it has been verified and matched against the common-dir repository identity. The common-dir state is only the source of whether verification is mandatory and where to find the committed signed manifest.

If the common-dir state says verification is required and `ManifestPath` or `ManifestPath + SignatureSuffix` is missing from the worktree, and Known Unsigned Binaries doesn't apply, verification must fail as a manifest verification failure. This prevents a malicious or stale checkout from making verification disappear by removing a previously active manifest.

### Known Unsigned Binaries

Commits from before the first signed manifest have none, and older branches of the source still pin them. `MTool` therefore contains a list with the SHA-256 hash of every file, and the path and target of every symlink, that the binary repositories had before signing.

When neither `ManifestPath` nor `ManifestPath + SignatureSuffix` exists, verification hashes every file of the repository except `ProposedManifestPath`, which only a review uses, and succeeds only if each one is in the list, and each link is one of the listed links. Anything else fails in the same way as a missing manifest. What is checked is the content, so it doesn't matter which commit is checked out or how a file got there. When a manifest or its signature exists, the list is not used, so a known old file never replaces a missing signature in a signed commit.

The list is generated once, from the history of all branches of the binary repositories, right before the first signed manifests are committed. LFS pointers already contain the SHA-256 hash of the file, so nothing has to be downloaded. It is committed in the source of `MTool`, embedded like the CA certificates, and never added to afterwards. The seven repositories checked in December 2026 have about 1200 distinct files, which is less than 40 KiB of hashes. The list trusts what the repositories contain when it is generated.

### Verification in Git Hooks

Repositories with `SignatureVerification` configured should verify from the managed hook dispatcher itself so ordinary non-Malterlib Git operations still trigger verification. The dispatcher is `Malterlib_BuildSystem_Repository_HookDispatcher.sh`, embedded into `MTool` and installed as the managed wrapper in the Git common hooks directory. It should read the Git-common-dir state and call a trusted `mib repo-verify-signatures --root "<repository-root>"` when that state says verification is required.

The dispatcher must not resolve `MTool` from `PATH` or from the repository being verified. For `Binaries/Malterlib`, that could execute the just-checked-out untrusted binary and let it report success. The hooks always use the `MTool` in `~/.Malterlib/bootstrap/<version>`, and the common-dir state has its path.

`update-repos` keeps that `MTool` at the latest build it knows about. Before it writes the common-dir state or installs the dispatcher, it installs the `MTool` that is running, so the hooks never use one that can't verify. After the verification of the repositories succeeded, it does the same with the `MTool` in the `Binaries/Malterlib` repository of the host. The path of the later one of these two builds is in `malterlib/signature-verifier` beside the state.

The latest build is the one with the latest build time, which every `MTool` contains (`CVersionInfo::m_BuildTime`). The installer sets the file time of the installed `MTool` to its build time. An `MTool` that is running compares that file time with its own build time, and has nothing to do when the installed one is the same or later. Nothing else is read, since this runs every time. An `MTool` that was installed before this has another file time, and is replaced by the first one that was built after that time. Reproducible builds have a fixed build time in 2024, so they never replace a release. The installer always makes the installed tools executable, since a signature doesn't cover the permissions of a file. `MTool` is copied last, so an installation that was interrupted is made again.

Required hooks:

- `post-checkout` for branch switches and file checkouts.
- `post-merge` for `git pull` and merges.
- `post-rewrite` for rebase and amend operations.

Post-operation hooks cannot reliably prevent the Git operation itself, so they are a hardening layer rather than the primary enforcement mechanism. On failure they must quarantine files in the same way as `update-repos` verification. Commit-time verification is not required; the important protection point is when a user moves the worktree to a new Git state through operations such as checkout, pull, merge, or rebase.

No separate verification hook scripts are needed. Existing hook management should still ensure the required hook types have the managed dispatcher installed, but repository signature verification should be built into the dispatcher rather than represented as additional scripts under `Repository.Hooks`. Existing hook ownership semantics should be preserved: hook types managed by Malterlib replace non-Malterlib repo-local hooks at those paths with a warning rather than chaining. When `core.hooksPath` is set, Git ignores the managed hooks, and hook management keeps warning about it as it does today.

### Phase One

Phase one should enable this only for `Binaries/Malterlib`, by setting the object in the `%Repository MalterlibBinaryRepositories->Unique()` block in `Malterlib_Core_RepositoryBinary.MHeader`, adjacent to the existing `LfsReleaseStore` and `ReleasePackage` configuration.

Example phase-one configuration:

```malterlib-build
Repository
{
	SignatureVerification {
		Include: [
			"*"
		]
		, Exclude: [
			"*.signature.json"
			, "LICENSE"
			, ".gitattributes"
			, "MToolBootstrapPackage.bound.json*" // Verified by mib and by release-package
		] // Bootstrap.version is signed, since it decides which directory the tools are installed in
		, Aliases: RepoPlatformFamily->SwitchWithError(
			"Unsupported platform: "
			, "macOS", [
				{Path: "mib", Target: "MTool"}
				, {Path: "MToolCMake", Target: "MTool"}
				, {Path: "MToolCTest", Target: "MTool"}
				, {Path: "DoxygenLibTool/libtool", Target: "../MTool"}
			]
			, "Linux", [
				{Path: "mib", Target: "MTool"}
				, {Path: "MToolCMake", Target: "MTool"}
				, {Path: "MToolCTest", Target: "MTool"}
			]
			, "Windows", [
				{Path: "mib.exe", Target: "MTool.exe"}
				, {Path: "MToolCMake.exe", Target: "MTool.exe"}
				, {Path: "MToolCTest.exe", Target: "MTool.exe"}
			]
		)
		, RequireTimestamp: true
		, ProposedManifestPath: ".manifest.proposed.json"
		, ManifestPath: ".manifest.json"
		, SignatureSuffix: ".signature.json"
	}
}
```

Out of scope for phase one:

- `Binaries/MalterlibLLVM`
- `Binaries/MalterlibSDK`
- `Binaries/MalterlibTest`

### Verification Timing and Policy

Verification timing:

- Write or refresh the Git-common-dir verification state before mutating the repository checkout when `SignatureVerification` is configured.
- Ensure the required hook types install the managed dispatcher, whose built-in verification path handles non-Malterlib Git operations.
- Compare the proposed policy manifest with the policy of the source, copy it to the policy manifest and sign that when applying the build artifact to the repository.
- Apply the build artifact to the repository so the actual manifest and signature are present in the checkout.
- Run verification after repository checkout/update has completed.
- Run verification after LFS release-store downloads have materialized files, and before anything from the repository is installed, copied or run.
- Fail repository update if verification fails.
- Generate or refresh the proposed policy manifest from the DSL during `update-repos`, only after the verification succeeded. A link that a commit put at that path is then rejected before anything is written through it. This does not change the active policy.

Verification policy:

- Treat verification as mandatory when the Git-common-dir state says verification is required, when `SignatureVerification` is configured, or when an actual signed `ManifestPath` is present in the checkout.
- Invoke verification through a trusted `MTool` path outside the repository being verified.
- Require the repository-root policy manifest and manifest signature file, except when both are missing and the repository contains only known unsigned binaries.
- Verify the policy manifest with `NCryptography::fg_VerifyFiles`, and always require a timestamp for it. `RequireTimestamp` in the manifest applies only to the other files, since the manifest can't decide how it is verified itself.
- Reject the policy manifest if its repository identity does not match the Git-common-dir state.
- Expand the verified manifest's wildcard policy against the repository root.
- Require adjacent signature files for every in-scope regular file.
- Verify every in-scope file with `NCryptography::fg_VerifyFiles`.
- Reject every link that is not a listed alias with the listed target, and require each target to be a verified regular file.
- Trust only CAs baked into the running `MTool` binary plus user-added CAs under `~/.Malterlib`.
- Require timestamp by default.
- Always require the post-quantum signature, both for the manifest and for the other files. There is no setting that turns it off.
- Reject modified content, missing manifest, missing manifest signature, wrong CA, missing timestamp, and malformed signature JSON.
- Quarantine unverified files before returning failure.
- If the manifest or manifest signature cannot be verified, quarantine all files in the repository before returning failure.

Quarantine must be effective on all supported platforms. Removing executable permissions is not enough on any of them: a shared library such as `MalterlibOverrideMalloc.dylib` loads without them, and Windows ignores them. A file that fails verification must therefore be moved out of the worktree, to a directory for the failed verification under `<git-common-dir>/malterlib/quarantine`, or deleted if it can't be moved.

`MTool` should expose a separate command for verification so bootstrap can verify a synced repository using the already bootstrapped binaries:

```bash
mib repo-verify-signatures --root "<repository-root>"
```

The command should load the repository's Git-common-dir verification state, verify the signed policy manifest at the supplied root path when verification is mandatory, expand the wildcard policy from the verified manifest, verify all matched files, quarantine files on failure, and return a non-zero exit code on failure. Trusted CAs must come from the running `MTool` binary and the user's local `~/.Malterlib` trust store, not from the repository config, signed manifest, or common-dir state.

When invoked with only `--root`, the command should read the Git-common-dir verification state for that repository. If the state requires verification, the command must verify even if the manifest is missing. If the state is missing, `update-repos` should recreate it before invoking verification when `SignatureVerification` is configured.

`mib` should expose a repository-management command for manual and CI verification before pushing repository updates:

```bash
./mib repo-verify-signatures
```

The `repo-verify-signatures` command should select repositories with `SignatureVerification` configured, committed signed manifests, or local verification state, refresh the Git-common-dir verification state when needed, and invoke the same file verification policy as `update-repos`. It is intended for humans and CI pipelines to validate the repository state they are about to push after applying build artifacts. It should support the standard repository filters used by other repository-management commands, such as repository name/type/tags where practical.

The command verifies the worktree, which is what a person wants after applying build artifacts. A pushed commit can differ from it, so the command should have an option for CI, `--require-clean`, that fails when a selected repository has modified, staged or untracked files. This includes a proposed manifest that `update-repos` changed, so CI also fails while a policy change is not committed. CI commits first, verifies with that option, and pushes the commits that were verified. The CI of the source should do the same when a change updates the pin of a binary repository, since that is what makes a commit of it reach users.

`repo-verify-signatures` may optionally report when the policy that the DSL generates differs from the committed signed `ManifestPath`, or from the committed `ProposedManifestPath`, but that drift is not a verification failure by default. It means a policy change has not yet been signed or committed for review. The committed signed manifest remains the authoritative policy.

## Repository DSL Implementation Notes

The BuildSystem repository parser already reads repository configuration such as `LfsReleaseStore` and `ReleasePackage` into `CRemoteProperties` and repository metadata.

Repository signature verification should follow the same pattern:

- Add a typed `CSignatureVerificationConfig` DSL object with wildcard policy fields.
- Use the evaluated `SignatureVerification` object only to generate the proposed policy, to check it before signing, and for the verification state.
- Write verification state under the repository Git common directory for signature-managed repositories.
- Add repository signature verification to the managed hook dispatcher embedded into `MTool`.
- Ensure signature-verification repositories install the managed dispatcher for the required hook types.
- Generate `SignatureVerification.ProposedManifestPath` from the evaluated DSL during `update-repos` for configured repositories.
- Check the proposed manifest against the evaluated DSL, copy it to `SignatureVerification.ManifestPath` and sign it when applying the build artifact to the repository.
- Add an update-repos verification phase after checkout/LFS materialization.
- Add `mib repo-verify-signatures --root <repository-root>` for bootstrap, hook, and low-level verification.
- Add `./mib repo-verify-signatures` for manual and CI repository verification before push.
- Keep verification opt-in per repository.

Wildcard matching should mirror license checking behavior: match both repository-relative paths and bare file names so simple patterns like `MTool*` work regardless of directory layout.

The verification phase should report exact failing files and the configured repository that required verification. If the manifest is invalid, the report should clearly distinguish manifest verification failure from individual file verification failure.

## Cryptographic Verification Policy

Release and repository signature verification should enforce:

- Signature over file contents and manifest.
- Certificate chain to a release CA trusted by the running `MTool`, either from the baked CA bundle or, for repositories only, the user-local `~/.Malterlib` trust store. Bootstrap and `release-package` trust only the CAs in `mib`.
- Code-signing EKU/key usage on signing certificates.
- A timestamp that verifies against the timestamp roots. An empty or otherwise invalid timestamp token fails verification, also when no timestamp is required.
- Signing certificate validity at timestamp generation time.
- No unexpected files for directory verification.
- The post-quantum signature and its chain, as in Post-Quantum Signatures.
- secp521r1 for the classical root and signing certificate. Timestamp services choose their own key types.

The current `fg_VerifyFiles` already handles content, manifest, certificate-chain, signature, and timestamp validation, and checks the certificate at timestamp generation time. It rejects a certificate whose key usage extensions do not allow code signing. Release use may need to require those extensions.

## Implementation Plan

1. Add this design document. (done)
2. Add Core code-signing command properties to the build DSL so signing is available without the optional Cloud module. (done)
3. Add per-target or per-output signing opt-in for build outputs. (done — `MalterlibCodeSigning_SignOutputs` drives a post-build hook placed after the OS signing tools, and the signature files are declared as outputs.)
4. Ensure build-server signing copies generated signature JSON files back. (done with the placeholder file, which `BuildServerTool` copies back)
5. Add the detached signature format to `CodeSigningManager` and `--code-signing-manager-sign-files`. (done)
6. Add post-quantum signatures (done):
   1. SLH-DSA-SHAKE-256f and ML-DSA-87 keys and certificates in the Cryptography module, including unsigned roots. BoringSSL doesn't decode SLH-DSA keys unless it is told to, so the functions that load certificates and keys have to name the algorithm. Neither algorithm takes a separate digest when it signs.
   2. The post-quantum signature in `fg_SignFiles`, for both formats, and in `fg_VerifyFiles`, and `fg_ExtractPostQuantumCertificate`.
   3. Both chains in the authorities and signing certificates of `CodeSigningManager`.
   4. The two files of the detached format in `MalterlibCloud`.
   5. Both roots in the tests and other callers that verify with the default options.
7. Add signed binaries, adjacent signatures, the post-quantum certificates that they refer to, the package-bound JSON and its detached signature to the `Binaries/Malterlib` repository artifacts. The text files, which are `*.crt`, `*.signature.json`, the package-bound JSON and the policy manifests, need exceptions from LFS in `.gitattributes`, as the pre-commit hook rejects text in LFS, and `-text` so that Git doesn't change their line ends. `check-license` needs exceptions for the certificates, signature files and manifests, in the license policy of the binary repositories and, for the root certificates, in that of Core. Otherwise it fails in CI.
8. Add verification of the detached format to the Cryptography module, since `fg_VerifyFiles` only verifies manifest signatures (done, `fg_VerifyDetachedSignature`). It requires a timestamp of the SHA-512 hash of the signature, as `mib` does, so that `release-package` never publishes a package that `mib` rejects for that. Use one payload list for the package-bound JSON and the release package, and verify the package before `release-package` replaces a published asset.
9. Add bootstrap archive pre-scan that rejects unsafe entry types and paths before extraction (done).
10. Prefer a post-quantum key exchange in the Network module, ML-KEM-1024 or X25519 with ML-KEM-768 by the preferred strength, so that connections between updated systems use it, and builds that only allow post-quantum cryptography can connect to them (done). The rest is described in Mal-183: rotation of certificates, rotating in post-quantum ones on all production systems, and then builds that only allow post-quantum cryptography. Set up new managers for the release keys with such a build, and create the release roots and signing certificates there, see CodeSigningManager.
11. Add bootstrap verification of the package before install using the CA material embedded in `Malterlib/Core/mib` (done, turned on by filling in the roots).
12. Add the typed `Repository.SignatureVerification` DSL config for repository signature policy generation (done).
13. Enable repository signature policy generation only for `Binaries/Malterlib` in phase one (done, turned on with `MalterlibVerifyBinarySignatures`).
14. Add Git-common-dir verification state generation for signature-managed repositories during `update-repos` (done).
15. Keep the newest known `MTool` in the bootstrap directory during `update-repos`, compared by build time, and store its path in the Git common directory (done).
16. Add repository signature verification to the managed hook dispatcher embedded into `MTool` (done).
17. Add generation of the proposed policy manifest during `update-repos`, and the check of it, manifest signing, and package-bound JSON signing to the build-artifact application flow (done, `mib repo-sign` and `mib prepare-release-package`).
18. Add repository update verification after checkout/LFS materialization, before anything from the repository is used (done).
19. Add `mib repo-verify-signatures --root <repository-root>`. It also checks the files in `.certificates`, which have to have exactly one certificate and nothing else (done).
20. Add `./mib repo-verify-signatures` for manual and CI verification before push (done).
21. Add quarantine that moves failed files out of the worktree (done).
22. Add the baked release CA and timestamp root bundles of MTool, and user-local CA loading from `~/.Malterlib` (done, `CTrustedRoots::fs_ForRepositories`).
23. Require the code-signing EKU and key usage extensions in release verification. (Added as `EVerifyFlag::mc_RequireKeyUsage` with the post-quantum signatures.)
24. Generate the list of known unsigned binaries with `Malterlib/Core/Scripts/ListUnsignedBinaries.sh` and embed it in `MTool` before `SignatureVerification` is enabled and the first signed manifests are committed.
25. Add the root files to `Malterlib/Core/Certificates` and list them in Core, where `release-package` and `MTool` get them from (`MalterlibBootstrapSignatureCAs`, `MalterlibBootstrapPostQuantumCAs` and `MalterlibBootstrapTimestampCAs`). `mib` still accepts unsigned packages then. Publish the signed package of the bootstrap version for every platform, and then land the `mib` with its copy of the roots, which rejects unsigned ones.
26. Add tests for build signing, bootstrap verification, and repository signature verification.

## Tests

Required test coverage:

- Build output signing produces `<file>.signature.json`, and creates it again when it was deleted.
- Build-server signing copies generated signature JSON files back.
- Applying MTool build artifacts to `Binaries/Malterlib` writes `MToolBootstrapPackage.bound.json` and its detached signature files into the repository.
- The detached signature format verifies with OpenSSL and with the LibreSSL of macOS, and its post-quantum signature with an OpenSSL that supports it.
- Verification fails when the post-quantum signature is missing, when its certificate is from another root, not for code signing or expired at the time of the timestamp, and when the content, the classical certificate, the classical signature or the timestamp token is not the one that it covers.
- Verification fails when a valid classical signature is combined with a post-quantum signature of another file.
- A stored SLH-DSA root and its key can be loaded again, issue a signing certificate, and verify its chain.
- Verification and bootstrap reject a signing certificate of another key type that a trusted root issued, in both chains.
- Applying a build artifact stores each post-quantum certificate once, and the signature of the policy manifest keeps its whole certificate.
- Verification with a classical root as the only one in the post-quantum list always rejects a post-quantum signature, also when it isn't required. Without any post-quantum root, verification only fails when the signature is required.
- Verification finds a post-quantum certificate by its digest, and fails when it isn't there or its content was changed.
- `CodeSigningManager` creates, renews and synchronizes both chains together, and doesn't sign with an authority or certificate that lacks one.
- Signing rejects a timestamp token whose time is too far from the clock or outside the validity of either signing certificate.
- `release-package` keeps the published asset when any of the five signature files is missing or invalid.
- Bootstrap rejects a signing certificate whose key usage doesn't include digital signatures, and installs only the files that the package-bound JSON lists.
- Verification rejects a post-quantum signing certificate without key usage extensions, and a classical one when they are required.
- Verification with only secp521r1 allowed rejects a classical chain of another key type.
- The classical roots in `mib` are secp521r1 and the post-quantum ones SLH-DSA-SHAKE-256f, and `MTool` has all of them. It can also have earlier roots, for older branches.
- Connections use a post-quantum group when the peers have one in common, and an elliptic curve otherwise. A peer that only allows a post-quantum group can connect, in both directions.
- Bootstrap verifies the post-quantum signature with OpenSSL 3.5 or later. With an earlier one and with LibreSSL it says that it doesn't, and with a version that it can't read it ends with an error.
- Bootstrap ends with an error without `openssl`, and installs none of the files that it made for `openssl`.
- Bootstrap ends with an error when OpenSSL 3.5 or later rejects the post-quantum signature or can't verify it.
- Applying a build artifact removes the certificates that no signature file refers to, leaves signature files inside signed directories as they are, and fails when `.certificates`, an entry in it, a signature file to change or a directory on the way to one is a link.
- A repository with an expired certificate in `.certificates`, and signatures from before it expired, passes verification. So does one with an unused certificate of a root that is no longer trusted.
- Bootstrap rejects a package without the post-quantum files, also when `openssl` can't verify them.
- Repository signature verification rejects a file in `.certificates` whose name doesn't match the digest of its content, or that isn't an ML-DSA-87 certificate, and a signature that refers to a certificate from a root that isn't trusted.
- Release-package generation can produce `MTool.tar.gz` from repository files without access to signing keys.
- `release-package` keeps the published asset when the new package has a missing, extra or changed file, or a package-bound JSON for another version, platform or architecture.
- `MTool.tar.gz` contains exactly the payload list of its platform, the package-bound JSON and its signature files.
- Bootstrap verifies the package-bound JSON signature before it extracts anything else.
- Bootstrap accepts a package whose signing certificate or timestamp certificate has expired after the timestamp.
- Bootstrap rejects a timestamp token for other data than the `.sig` file, and accepts tokens of every configured timestamp service.
- Bootstrap rejects files whose digests do not match the signed package-bound JSON.
- Bootstrap rejects regular files not listed in the signed package-bound JSON, and packages that lack a listed file.
- Bootstrap rejects package-bound JSON for the wrong bootstrap version, platform, or architecture.
- Bootstrap accepts only explicitly expected alias symlinks and rejects hardlinks, unexpected symlinks, device nodes, FIFOs, sockets, or other non-regular entries.
- Bootstrap verification uses CA material manually embedded in `Malterlib/Core/mib`.
- Bootstrap verification does not trust user-added CAs under `~/.Malterlib` for initial bootstrap.
- Bootstrap rejects a missing or invalid signature, certificate or timestamp.
- Bootstrap rejects certificates whose CA is only trusted by the system, with OpenSSL and with the LibreSSL of macOS.
- Applying the build artifact fails without signing the package-bound JSON when a file to be packaged other than `LICENSE` has no valid signature.
- Bootstrap rejects a signing certificate from the wrong CA or without the code-signing usage, and a timestamp from the wrong root.
- Bootstrap rejects unsafe archive contents.
- Bootstrap leaves no directory for the version in `~/.Malterlib/bootstrap` when it fails.
- Bootstrap uses an installed bootstrap version without verifying it again.
- Repository signature verification succeeds for valid `Binaries/Malterlib` contents.
- `update-repos` writes verification state under the repository Git common directory without storing include/exclude/alias policy there for configured repositories.
- Configured repositories fail closed on missing manifest files unless they contain only known unsigned binaries.
- A repository works before its first signed manifest is committed, and is verified against the known unsigned binaries.
- `update-repos` ensures the managed hook dispatcher is installed for required hook types in configured repositories.
- The managed hook dispatcher invokes repository signature verification for required hook types when Git-common-dir state requires it.
- The managed hook dispatcher invokes the `MTool` in the bootstrap directory.
- `update-repos` installs the newest known `MTool` into the bootstrap directory, before it enables the hooks, also when the file time of the installed one is later, and never one that was built earlier.
- `post-checkout`, `post-merge`, and `post-rewrite` hooks invoke repository signature verification after non-Malterlib Git operations.
- Commit-time verification is intentionally not required; verification runs when Git operations move the worktree to a new state.
- Repository signature verification is still required when `.manifest.json` is removed from the worktree but common-dir state says verification is required.
- Repository signature verification requires a signed repository-root manifest.
- Repository signature verification rejects signed policy manifests whose repository identity does not match the current Git-common-dir state.
- Hook/post-checkout repository signature verification accepts older signed policy manifests so old branches with old file lists can still be checked out.
- Repository signature verification rejects missing manifest files.
- Repository signature verification rejects invalid manifest signatures.
- `update-repos` writes `.manifest.proposed.json` from the DSL, and the active policy does not change until it is signed and committed as `.manifest.json`.
- Applying the build artifact copies `.manifest.proposed.json` to `.manifest.json` and signs it when it matches the policy of the source.
- Applying the build artifact fails without signing anything when `.manifest.proposed.json` is missing, edited or outdated.
- Commits from before signing verify against the known unsigned binaries. They fail when a file or link is changed, or one that is not known is added.
- A commit with a manifest fails when a file has no signature, also when the file is a known unsigned binary.
- Repository signature verification rejects links that are not listed, links with another target, and links whose target is not a verified file in the repository.
- `update-repos` runs, installs and copies nothing from a repository that failed verification.
- Repository signature verification uses the signed wildcard policy from the checked-out manifest.
- Repository signature verification rejects tampered content.
- Repository signature verification rejects missing manifest signature files.
- Repository signature verification rejects manifest signatures from untrusted CAs.
- Repository signature verification succeeds for signatures chained to a CA baked into `MTool`.
- Repository signature verification succeeds for signatures chained to a user-added CA under `~/.Malterlib`.
- Repository signature verification does not trust CA paths from repository DSL, the signed manifest, or Git-common-dir state.
- Repository signature verification quarantines failed files when file verification fails.
- Repository signature verification quarantines all repository files when manifest verification fails.
- Quarantined files are no longer in the worktree on any platform, including shared libraries.
- Verification rejects empty and invalid timestamp tokens, and timestamps from a root that is not a timestamp root.
- `mib repo-verify-signatures --root <repository-root>` reads Git-common-dir verification state when invoked with only a root path.
- `mib repo-verify-signatures --root <repository-root>` succeeds and fails with the same policy as update-repos verification.
- `./mib repo-verify-signatures` verifies all selected repositories with configured `SignatureVerification`, committed signed manifests, or local verification state.
- `./mib repo-verify-signatures` may report that the signed manifest differs from the policy of the DSL but does not fail on that drift by default.
- `./mib repo-verify-signatures --require-clean` fails on modified, staged or untracked files.
- `./mib repo-verify-signatures` is suitable for CI before pushing repository updates.

## Open Questions

- Which CA files should the initial `MToolTrustedSignatureCAs`, `MToolTrustedPostQuantumCAs` and `MToolTrustedTimestampCAs` DSL lists bake into `MTool`?
- How should the manually embedded bootstrap CA material in `Malterlib/Core/mib` be represented and updated?
- Should `BuildServerTool` output-file support be added before signing integration, or should the placeholder-output workaround be used temporarily?
- Which binaries in `Binaries/Malterlib` are mandatory signed files for each platform?
