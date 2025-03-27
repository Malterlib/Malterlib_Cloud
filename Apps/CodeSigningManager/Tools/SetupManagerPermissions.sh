#!/bin/bash
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# Configure CodeSigningManager roles and their access to SecretsManager.
#
# Run DRY_RUN=1 ./SetupManagerPermissions.sh to preview grants. Omit DRY_RUN to apply them.
# Even in a preview, looking up the host ID of a separate command line creates
# a trust store and host identity if the store is missing.
#
# All three roles are enabled by default. Set a role's *_ENABLED variable
# to 0 to skip it. Roles can share a CodeSigningManager deployment.
#
# AUTHORITY_MANAGER manages authority certificates and their private keys.
# SIGNCERT_MANAGER manages signing certificates and their private keys.
# Its user can also read authority keys to issue signing certificates.
# SIGNING lets the host read signing keys without user authentication.
# Use SetupClientPermissions.sh separately for clients that request signing.
#
# Set *_BIN to the executable path. Managers run locally when their *_SSH
# is empty. Empty or unset *_CLI_BIN and *_CLI_SSH inherit the corresponding
# manager settings, so clearing *_CLI_SSH cannot override a remote manager.
# If the path or SSH destination differs, setup connects the separate
# command line to its manager and grants DistributedApp/RunCommandLine.
#
# When adding grants, the script finds or creates each user by name on
# the role's manager, even for a remote command line. It imports the user's
# public data into SecretsManager. Private authentication data stays on the manager.
# User grants require Password by default. Set AUTHORITY_USER_PASSWORD or
# SIGNCERT_USER_PASSWORD to register a missing Password factor.
#
# REMOVE=1 removes grants for the selected roles and patterns. Users and trust
# connections remain. Add DRY_RUN=1 to preview removal.
# Removing common SecretsManager host grants requires all three roles enabled.
# Removing DistributedApp/RunCommandLine requires both management roles enabled.
# If both management roles use the same host and user IDs, removing either
# role removes the shared grants for SecretsManager/Command/SetSecretProperties
# and for reading the selected authority private keys.

set -euo pipefail

SECRETS_MANAGER_BIN="${SECRETS_MANAGER_BIN:-/opt/Deploy/Malterlib_All/SecretsManager}"
SECRETS_MANAGER_SSH="${SECRETS_MANAGER_SSH:-}"          # Leave empty to run SecretsManager locally.

# Use the same executable path and SSH destination for roles on the same deployment.
AUTHORITY_MANAGER_BIN="${AUTHORITY_MANAGER_BIN:-/opt/Deploy/Malterlib_All/CodeSigningManager}"
AUTHORITY_MANAGER_SSH="${AUTHORITY_MANAGER_SSH:-}"
AUTHORITY_MANAGER_ENABLED="${AUTHORITY_MANAGER_ENABLED:-1}"

SIGNCERT_MANAGER_BIN="${SIGNCERT_MANAGER_BIN:-/opt/Deploy/Malterlib_All/CodeSigningManager}"
SIGNCERT_MANAGER_SSH="${SIGNCERT_MANAGER_SSH:-}"
SIGNCERT_MANAGER_ENABLED="${SIGNCERT_MANAGER_ENABLED:-1}"

SIGNING_BIN="${SIGNING_BIN:-/opt/Deploy/Malterlib_All/CodeSigningManager}"
SIGNING_SSH="${SIGNING_SSH:-}"
SIGNING_ENABLED="${SIGNING_ENABLED:-1}"

# The script treats the command line as separate if its executable path or SSH destination differs from the manager's.
AUTHORITY_CLI_BIN="${AUTHORITY_CLI_BIN:-$AUTHORITY_MANAGER_BIN}"
AUTHORITY_CLI_SSH="${AUTHORITY_CLI_SSH:-$AUTHORITY_MANAGER_SSH}"
SIGNCERT_CLI_BIN="${SIGNCERT_CLI_BIN:-$SIGNCERT_MANAGER_BIN}"
SIGNCERT_CLI_SSH="${SIGNCERT_CLI_SSH:-$SIGNCERT_MANAGER_SSH}"

AUTHORITY_USER_NAME="${AUTHORITY_USER_NAME:-AuthorityManagement}"
SIGNCERT_USER_NAME="${SIGNCERT_USER_NAME:-SigningCertManagement}"
# An empty password skips Password registration and leaves existing factors intact.
AUTHORITY_USER_PASSWORD="${AUTHORITY_USER_PASSWORD:-}"
SIGNCERT_USER_PASSWORD="${SIGNCERT_USER_PASSWORD:-}"
AUTH_FACTORS="${AUTH_FACTORS:-Password}"                # Password,U2F accepts either. [[Password,U2F]] requires both.
AUTH_LIFETIME="${AUTH_LIFETIME:-10}"                    # Maximum age of cached authentication in minutes. Use -1 to disable this limit.

# The signing certificate pattern matches the combined authority#certificate name.
AUTHORITY_PATTERN="${AUTHORITY_PATTERN:-*}"
SIGNINGCERT_PATTERN="${SIGNINGCERT_PATTERN:-*}"

DRY_RUN="${DRY_RUN:-0}"                                 # 1 previews grants. Host ID lookup can still create a trust store.
REMOVE="${REMOVE:-0}"                                   # 1 removes grants for the selected roles.

AUTHORITY_PREFIX="org.malterlib.codesign.authority"
SIGNINGCERT_PREFIX="org.malterlib.codesign.signingcert"
SECRETSMANAGER_NS="com.malterlib/Cloud/SecretsManager"
AUTHENTICATION_NS="com.malterlib/Concurrency/DistributedActorAuthentication"
COMMANDLINE_NS="com.malterlib/Concurrency/Commandline"

# Keep the help text on lines 5 through 38.
if [[ "${1:-}" == "--help" || "${1:-}" == "-h" ]]; then
	sed -n '5,38p' "$0"
	echo ""
	echo "Set the environment variables listed near the top of SetupManagerPermissions.sh."
	echo "AUTHORITY_PATTERN and SIGNINGCERT_PATTERN both default to matching all names."
	exit 0
fi

for setting in REMOVE DRY_RUN AUTHORITY_MANAGER_ENABLED SIGNCERT_MANAGER_ENABLED SIGNING_ENABLED; do
	[[ "${!setting}" == "0" || "${!setting}" == "1" ]] || { echo "Invalid value '${!setting}' for $setting. Expected 0 or 1." >&2; exit 1; }
done

PERM_CMD="--trust-permission-add"
[[ "$REMOVE" == "1" ]] && PERM_CMD="--trust-permission-remove"

# SSH passes one command string to the remote shell, so preserve argument boundaries.
quote_cmd() {
	local out="" a
	for a in "$@"; do out+="$(printf '%q' "$a") "; done
	printf '%s' "$out"
}

host_run() {
	local ssh_target="$1"; shift
	if [[ "$DRY_RUN" == "1" ]]; then
		[[ -n "$ssh_target" ]] && echo "    [preview] On $ssh_target run $(quote_cmd "$@")" || echo "    [preview] $(quote_cmd "$@")"
		return 0
	fi
	if [[ -n "$ssh_target" ]]; then ssh "$ssh_target" "$(quote_cmd "$@")"; else "$@"; fi
}

# Keep passwords out of command arguments and preview output.
host_run_stdin() {
	local ssh_target="$1" stdin_data="$2"; shift 2
	if [[ "$DRY_RUN" == "1" ]]; then
		echo "    [preview] Supply input on stdin to $(quote_cmd "$@")"
		return 0
	fi
	if [[ -n "$ssh_target" ]]; then
		printf '%s\n' "$stdin_data" | ssh "$ssh_target" "$(quote_cmd "$@")"
	else
		printf '%s\n' "$stdin_data" | "$@"
	fi
}

# host_capture ignores DRY_RUN. Even a host ID query can initialize the trust store.
host_capture() {
	local ssh_target="$1"; shift
	if [[ -n "$ssh_target" ]]; then ssh "$ssh_target" "$(quote_cmd "$@")"; else "$@"; fi
}

first_token() { grep -xE '[A-Za-z0-9_-]{8,}' | head -n 1 || true; }
last_line()   { grep -vE '^[[:space:]]*$' | tail -n 1 || true; }

discover_host_id() {
	local ssh_target="$1" bin="$2" configure="${3:-}"
	if [[ -n "$configure" ]]; then
		host_capture "$ssh_target" "$bin" --remote-command-line-configure --trust-host-id 2>/dev/null | first_token || true
	else
		host_capture "$ssh_target" "$bin" --trust-host-id 2>/dev/null | first_token || true
	fi
}

json_array() {
	local out="[" first=1 e
	for e in "$@"; do [[ $first -eq 0 ]] && out+=","; out+="\"$e\""; first=0; done
	printf '%s]' "$out"
}

# Existing connections may still lack trust for one or more requested namespaces.
ensure_connection() {
	local from_label="$1" from_ssh="$2" from_bin="$3" configure="$4"
	local to_label="$5" to_ssh="$6" to_bin="$7" to_host_id="$8" ns_json="$9"
	local -a pfx=(); [[ -n "$configure" ]] && pfx=(--remote-command-line-configure)

	if [[ -n "$to_host_id" ]] \
		&& host_capture "$from_ssh" "$from_bin" ${pfx[@]+"${pfx[@]}"} --trust-connection-list 2>/dev/null | grep -qF -- "$to_host_id"; then
		echo "  [ok] Found a connection from $from_label to $to_label ($to_host_id)"
		[[ "$REMOVE" == "1" ]] && return 0
		local ns
		for ns in $(printf '%s' "$ns_json" | tr -d '[]"' | tr ',' ' '); do
			host_run "$from_ssh" "$from_bin" ${pfx[@]+"${pfx[@]}"} --trust-namespace-add-trusted-host --namespace "$ns" "$to_host_id"
		done
		return 0
	fi

	if [[ "$REMOVE" == "1" ]]; then
		echo "  [skip] No connection found from $from_label to $to_label"
		return 0
	fi

	echo "  [connect] Connect $from_label to $to_label and trust $ns_json"
	if [[ "$DRY_RUN" == "1" ]]; then
		echo "    [preview] On $to_label run $(quote_cmd "$to_bin" --trust-generate-ticket)"
		echo "    [preview] On $from_label run $(quote_cmd "$from_bin" ${pfx[@]+"${pfx[@]}"} --trust-connection-add --trusted-namespaces "$ns_json" '<ticket>')"
		return 0
	fi
	local ticket
	ticket="$(host_capture "$to_ssh" "$to_bin" --trust-generate-ticket | last_line)"
	[[ -z "$ticket" ]] && { echo "  [error] No connection ticket returned by $to_label" >&2; return 1; }
	host_run "$from_ssh" "$from_bin" ${pfx[@]+"${pfx[@]}"} --trust-connection-add --trusted-namespaces "$ns_json" "$ticket"
}

format_auth_factors() {
	local factors="$1"
	if [[ "$factors" =~ ^\[.*\]$ ]]; then
		if [[ "$factors" == *'"'* ]]; then printf '%s' "$factors"; else printf '%s' "$factors" | sed -E 's/[A-Za-z0-9_]+/"&"/g'; fi
		return
	fi
	if [[ "$factors" == *","* ]]; then
		local parts=() p out="[" first=1
		IFS=',' read -ra parts <<< "$factors"
		for p in "${parts[@]}"; do [[ $first -eq 0 ]] && out+=","; out+="\"$p\""; first=0; done
		printf '%s]' "$out"; return
	fi
	printf '%s' "$factors"
}
AUTH_FACTORS_FMT="$(format_auth_factors "$AUTH_FACTORS")"

grant_on() {
	local tgt_ssh="$1" tgt_bin="$2" host_id="$3" user="$4" permission="$5"
	[[ -z "$host_id" ]] && { echo "  [error] Missing host ID for '$permission'" >&2; return 1; }
	local -a cmd=("$tgt_bin" "$PERM_CMD" --host "$host_id")
	if [[ -n "$user" ]]; then
		cmd+=(--user "$user")
		[[ "$REMOVE" != "1" && -n "$AUTH_FACTORS_FMT" ]] && cmd+=(--authentication-factors "$AUTH_FACTORS_FMT" --max-lifetime "$AUTH_LIFETIME")
	fi
	cmd+=(-- "$permission")
	host_run "$tgt_ssh" "${cmd[@]}"
}
grant_sm() { grant_on "$SECRETS_MANAGER_SSH" "$SECRETS_MANAGER_BIN" "$1" "$2" "$3"; }

# Never turn a missing user ID into a host grant.
grant_sm_user() { [[ -n "$2" || "$REMOVE" != "1" ]] || return 0; [[ -n "$2" ]] || { echo "  [error] Missing user ID for '$3'" >&2; return 1; }; grant_sm "$1" "$2" "$3"; }

grant_common_host() {
	local host_id="$1"
	# A role outside this removal can share the same host.
	if [[ "$REMOVE" == "1" && "$AUTHORITY_MANAGER_ENABLED$SIGNCERT_MANAGER_ENABLED$SIGNING_ENABLED" != "111" ]]; then
		echo "  [keep] Keeping common SecretsManager host grants for $host_id because some roles were skipped."
		return 0
	fi
	grant_sm "$host_id" "" "SecretsManager/Command/SubscribeToChanges"
	grant_sm "$host_id" "" "SecretsManager/Command/GetSecretProperties"
	grant_sm "$host_id" "" "SecretsManager/Command/GetSecret"
	grant_sm "$host_id" "" "SecretsManager/Read/SemanticID/${AUTHORITY_PREFIX}#${AUTHORITY_PATTERN}/Tag/Public"
	grant_sm "$host_id" "" "SecretsManager/Read/SemanticID/${SIGNINGCERT_PREFIX}#${SIGNINGCERT_PATTERN}/Tag/Public"
}

# In tab-separated output, --trust-user-list quotes the ID in column 1 and the name in column 2.
find_user_id() {
	local ssh_target="$1" bin="$2" user_name="$3"
	host_capture "$ssh_target" "$bin" --trust-user-list --table-type tab-separated 2>/dev/null \
		| awk -F '\t' -v n="\"$user_name\"" 'NF>=2 && $2==n {gsub(/"/, "", $1); print $1; exit}'
}

add_password_factor() {
	local csm_ssh="$1" csm_bin="$2" user_name="$3" password="$4" uid="$5"
	echo "    [auth-factor] Register Password for '$user_name'"
	host_run_stdin "$csm_ssh" "$password"$'\n'"$password" \
		"$csm_bin" --trust-user-add-authentication-factor --authentication-factor Password "$uid"
}

# ENSURE_USER_RESULT stays empty if removal cannot find the user.
ENSURE_USER_RESULT=""
ensure_user() {
	local csm_ssh="$1" csm_bin="$2" user_name="$3" password="$4"
	ENSURE_USER_RESULT=""
	local uid
	uid="$(find_user_id "$csm_ssh" "$csm_bin" "$user_name" || true)"
	if [[ -n "$uid" ]]; then
		echo "  [ok] Found user '$user_name' ($uid)"
		if [[ "$REMOVE" != "1" && -n "$password" ]] \
			&& ! host_capture "$csm_ssh" "$csm_bin" --trust-user-list-authentication-factors "$uid" 2>/dev/null | grep -qF Password; then
			add_password_factor "$csm_ssh" "$csm_bin" "$user_name" "$password" "$uid"
		fi
		ENSURE_USER_RESULT="$uid"
		return 0
	fi
	if [[ "$REMOVE" == "1" ]]; then
		echo "  [skip] No ID found for '$user_name'. Skipping user grants."
		return 0
	fi
	if [[ "$DRY_RUN" == "1" ]]; then
		echo "  [preview] Create user '$user_name'"
		ENSURE_USER_RESULT="<new-${user_name}-id>"
		return 0
	fi
	echo "  [create] Creating user '$user_name'"
	uid="$(host_capture "$csm_ssh" "$csm_bin" --trust-user-add "$user_name" | first_token)"
	[[ -z "$uid" ]] && { echo "  [error] No ID returned when creating user '$user_name'" >&2; return 1; }
	if [[ -n "$password" ]]; then
		add_password_factor "$csm_ssh" "$csm_bin" "$user_name" "$password" "$uid"
	else
		echo "    [warn] No password supplied for '$user_name'. Register the required authentication factors manually." >&2
	fi
	ENSURE_USER_RESULT="$uid"
}

import_user_public() {
	local csm_ssh="$1" csm_bin="$2" user_id="$3"
	if [[ "$DRY_RUN" == "1" ]]; then
		echo "  [preview] Import public data for '$user_id' into SecretsManager"
		return 0
	fi
	local blob
	blob="$(host_capture "$csm_ssh" "$csm_bin" --trust-user-export "$user_id" | last_line)"
	[[ -z "$blob" ]] && { echo "  [error] No export data returned for user '$user_id'" >&2; return 1; }
	echo "  [import] Import public data for '$user_id' into SecretsManager"
	host_run "$SECRETS_MANAGER_SSH" "$SECRETS_MANAGER_BIN" --trust-user-import "$blob"
}

ROLE_USER_ID=""
setup_management_role() {
	local label="$1" csm_ssh="$2" csm_bin="$3" csm_host_id="$4"
	local cli_ssh="$5" cli_bin="$6" user_name="$7" password="$8"
	ROLE_USER_ID=""

	local local_cli=1
	if [[ "$cli_bin" != "$csm_bin" || "$cli_ssh" != "$csm_ssh" ]]; then
		local_cli=0
	fi

	echo ""
	if [[ $local_cli -eq 1 ]]; then
		echo "Manage $label from the manager itself"
	else
		echo "Manage $label from a separate command line"
		local cli_host_id
		cli_host_id="$(discover_host_id "$cli_ssh" "$cli_bin" configure)"
		[[ -z "$cli_host_id" ]] && { echo "Cannot read the host ID of the remote $label command line." >&2; exit 1; }
		echo "  Command line host ID  $cli_host_id"
		ensure_connection "$label-cli" "$cli_ssh" "$cli_bin" configure "$label-manager" "$csm_ssh" "$csm_bin" "$csm_host_id" "$CMDLINE_NS_JSON"
		# Both management roles may rely on the same RunCommandLine grant.
		if [[ "$REMOVE" != "1" || "$AUTHORITY_MANAGER_ENABLED$SIGNCERT_MANAGER_ENABLED" == "11" ]]; then
			grant_on "$csm_ssh" "$csm_bin" "$cli_host_id" "" "DistributedApp/RunCommandLine"
		fi
	fi

	# Even for remote commands, the manager needs the user's private data to sign authentication requests.
	ensure_user "$csm_ssh" "$csm_bin" "$user_name" "$password"
	ROLE_USER_ID="$ENSURE_USER_RESULT"
	[[ "$REMOVE" == "1" ]] && return 0
	import_user_public "$csm_ssh" "$csm_bin" "$ROLE_USER_ID"
}

check_local_bin() {
	local ssh_target="$1" bin="$2" label="$3"
	[[ -z "$ssh_target" && ! -x "$bin" ]] && { echo "Cannot run $label at $bin. Check the path and execute permissions." >&2; exit 1; }
	return 0
}

if [[ "$AUTHORITY_MANAGER_ENABLED" != "1" && "$SIGNCERT_MANAGER_ENABLED" != "1" && "$SIGNING_ENABLED" != "1" ]]; then
	echo "Set AUTHORITY_MANAGER_ENABLED, SIGNCERT_MANAGER_ENABLED or SIGNING_ENABLED to 1." >&2
	exit 1
fi
check_local_bin "$SECRETS_MANAGER_SSH" "$SECRETS_MANAGER_BIN" "SecretsManager"
if [[ "$AUTHORITY_MANAGER_ENABLED" == "1" ]]; then
	check_local_bin "$AUTHORITY_MANAGER_SSH" "$AUTHORITY_MANAGER_BIN" "Authority manager"
	if [[ "$AUTHORITY_CLI_BIN" != "$AUTHORITY_MANAGER_BIN" || "$AUTHORITY_CLI_SSH" != "$AUTHORITY_MANAGER_SSH" ]]; then
		check_local_bin "$AUTHORITY_CLI_SSH" "$AUTHORITY_CLI_BIN" "Authority command line"
	fi
fi
if [[ "$SIGNCERT_MANAGER_ENABLED" == "1" ]]; then
	check_local_bin "$SIGNCERT_MANAGER_SSH" "$SIGNCERT_MANAGER_BIN" "Signing certificate manager"
	if [[ "$SIGNCERT_CLI_BIN" != "$SIGNCERT_MANAGER_BIN" || "$SIGNCERT_CLI_SSH" != "$SIGNCERT_MANAGER_SSH" ]]; then
		check_local_bin "$SIGNCERT_CLI_SSH" "$SIGNCERT_CLI_BIN" "Signing certificate command line"
	fi
fi
if [[ "$SIGNING_ENABLED" == "1" ]]; then
	check_local_bin "$SIGNING_SSH" "$SIGNING_BIN" "Signing"
fi

[[ "$DRY_RUN" == "1" ]] && { echo "Previewing permission changes. Looking up a separate command line's host ID creates its trust store and identity if missing."; echo ""; }
[[ "$REMOVE" == "1" ]] && { echo "Selected operation is permission removal."; echo ""; }

echo "Looking up host IDs"
SECRETS_HOST_ID="$(discover_host_id "$SECRETS_MANAGER_SSH" "$SECRETS_MANAGER_BIN")"
[[ -z "$SECRETS_HOST_ID" ]] && { echo "Cannot read the SecretsManager host ID" >&2; exit 1; }
echo "  SecretsManager:        $SECRETS_HOST_ID"

AUTHORITY_HOST_ID=""; SIGNCERT_HOST_ID=""; SIGNING_HOST_ID=""
if [[ "$AUTHORITY_MANAGER_ENABLED" == "1" ]]; then
	AUTHORITY_HOST_ID="$(discover_host_id "$AUTHORITY_MANAGER_SSH" "$AUTHORITY_MANAGER_BIN")"
	[[ -z "$AUTHORITY_HOST_ID" ]] && { echo "Cannot read the authority manager host ID" >&2; exit 1; }
	echo "  Authority manager:     $AUTHORITY_HOST_ID"
fi
if [[ "$SIGNCERT_MANAGER_ENABLED" == "1" ]]; then
	SIGNCERT_HOST_ID="$(discover_host_id "$SIGNCERT_MANAGER_SSH" "$SIGNCERT_MANAGER_BIN")"
	[[ -z "$SIGNCERT_HOST_ID" ]] && { echo "Cannot read the signing certificate manager host ID" >&2; exit 1; }
	echo "  Signing certificate manager:  $SIGNCERT_HOST_ID"
fi
if [[ "$SIGNING_ENABLED" == "1" ]]; then
	SIGNING_HOST_ID="$(discover_host_id "$SIGNING_SSH" "$SIGNING_BIN")"
	[[ -z "$SIGNING_HOST_ID" ]] && { echo "Cannot read the signing host ID" >&2; exit 1; }
	echo "  Signing:               $SIGNING_HOST_ID"
fi

SM_AUTH_NS_JSON="$(json_array "$SECRETSMANAGER_NS" "$AUTHENTICATION_NS")"
SM_NS_JSON="$(json_array "$SECRETSMANAGER_NS")"
CMDLINE_NS_JSON="$(json_array "$COMMANDLINE_NS")"

echo ""
echo "Checking manager connections to SecretsManager"
[[ "$AUTHORITY_MANAGER_ENABLED" == "1" ]] \
	&& ensure_connection "authority-manager" "$AUTHORITY_MANAGER_SSH" "$AUTHORITY_MANAGER_BIN" "" \
		"SecretsManager" "$SECRETS_MANAGER_SSH" "$SECRETS_MANAGER_BIN" "$SECRETS_HOST_ID" "$SM_AUTH_NS_JSON"
[[ "$SIGNCERT_MANAGER_ENABLED" == "1" ]] \
	&& ensure_connection "signcert-manager" "$SIGNCERT_MANAGER_SSH" "$SIGNCERT_MANAGER_BIN" "" \
		"SecretsManager" "$SECRETS_MANAGER_SSH" "$SECRETS_MANAGER_BIN" "$SECRETS_HOST_ID" "$SM_AUTH_NS_JSON"
[[ "$SIGNING_ENABLED" == "1" ]] \
	&& ensure_connection "signing" "$SIGNING_SSH" "$SIGNING_BIN" "" \
		"SecretsManager" "$SECRETS_MANAGER_SSH" "$SECRETS_MANAGER_BIN" "$SECRETS_HOST_ID" "$SM_NS_JSON"

AUTHORITY_USER_ID=""; SIGNCERT_USER_ID=""
if [[ "$AUTHORITY_MANAGER_ENABLED" == "1" ]]; then
	setup_management_role "authority" "$AUTHORITY_MANAGER_SSH" "$AUTHORITY_MANAGER_BIN" "$AUTHORITY_HOST_ID" \
		"$AUTHORITY_CLI_SSH" "$AUTHORITY_CLI_BIN" "$AUTHORITY_USER_NAME" "$AUTHORITY_USER_PASSWORD"
	AUTHORITY_USER_ID="$ROLE_USER_ID"
fi
if [[ "$SIGNCERT_MANAGER_ENABLED" == "1" ]]; then
	setup_management_role "signcert" "$SIGNCERT_MANAGER_SSH" "$SIGNCERT_MANAGER_BIN" "$SIGNCERT_HOST_ID" \
		"$SIGNCERT_CLI_SSH" "$SIGNCERT_CLI_BIN" "$SIGNCERT_USER_NAME" "$SIGNCERT_USER_PASSWORD"
	SIGNCERT_USER_ID="$ROLE_USER_ID"
fi

echo ""
echo "SecretsManager grants by role"
if [[ "$AUTHORITY_MANAGER_ENABLED" == "1" ]]; then
	echo "  Authority manager ($AUTHORITY_HOST_ID), user '$AUTHORITY_USER_NAME' ($AUTHORITY_USER_ID)"
	grant_common_host "$AUTHORITY_HOST_ID"
	grant_sm_user "$AUTHORITY_HOST_ID" "$AUTHORITY_USER_ID" "SecretsManager/Command/SetSecretProperties"
	grant_sm_user "$AUTHORITY_HOST_ID" "$AUTHORITY_USER_ID" "SecretsManager/Read/SemanticID/${AUTHORITY_PREFIX}#${AUTHORITY_PATTERN}/Tag/Private"
	grant_sm_user "$AUTHORITY_HOST_ID" "$AUTHORITY_USER_ID" "SecretsManager/Write/SemanticID/${AUTHORITY_PREFIX}#${AUTHORITY_PATTERN}/Tag/Private"
	grant_sm_user "$AUTHORITY_HOST_ID" "$AUTHORITY_USER_ID" "SecretsManager/Write/SemanticID/${AUTHORITY_PREFIX}#${AUTHORITY_PATTERN}/Tag/Public"
fi
if [[ "$SIGNCERT_MANAGER_ENABLED" == "1" ]]; then
	echo "  Signing certificate manager ($SIGNCERT_HOST_ID), user '$SIGNCERT_USER_NAME' ($SIGNCERT_USER_ID)"
	grant_common_host "$SIGNCERT_HOST_ID"
	grant_sm_user "$SIGNCERT_HOST_ID" "$SIGNCERT_USER_ID" "SecretsManager/Command/SetSecretProperties"
	grant_sm_user "$SIGNCERT_HOST_ID" "$SIGNCERT_USER_ID" "SecretsManager/Read/SemanticID/${SIGNINGCERT_PREFIX}#${SIGNINGCERT_PATTERN}/Tag/Private"
	grant_sm_user "$SIGNCERT_HOST_ID" "$SIGNCERT_USER_ID" "SecretsManager/Write/SemanticID/${SIGNINGCERT_PREFIX}#${SIGNINGCERT_PATTERN}/Tag/Private"
	grant_sm_user "$SIGNCERT_HOST_ID" "$SIGNCERT_USER_ID" "SecretsManager/Write/SemanticID/${SIGNINGCERT_PREFIX}#${SIGNINGCERT_PATTERN}/Tag/Public"
	# Issuing a signing certificate requires the authority key.
	grant_sm_user "$SIGNCERT_HOST_ID" "$SIGNCERT_USER_ID" "SecretsManager/Read/SemanticID/${AUTHORITY_PREFIX}#${AUTHORITY_PATTERN}/Tag/Private"
fi
if [[ "$SIGNING_ENABLED" == "1" ]]; then
	echo "  Signing host $SIGNING_HOST_ID (host permission to read matching signing keys)"
	grant_common_host "$SIGNING_HOST_ID"
	grant_sm "$SIGNING_HOST_ID" "" "SecretsManager/Read/SemanticID/${SIGNINGCERT_PREFIX}#${SIGNINGCERT_PATTERN}/Tag/Private"
fi

echo ""
[[ "$DRY_RUN" == "1" ]] && echo "Preview complete. No grants changed." || echo "Finished processing manager permissions."
echo ""
echo "Client grants are managed separately."
echo "Use SetupClientPermissions.sh on the signing manager to change them."
