#!/bin/bash
# Copyright © Unbroken AB
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# Run against the signing manager. The host ID belongs to the calling client.

set -e

CODE_SIGNING_MANAGER="/opt/Deploy/Malterlib_All/CodeSigningManager"
HOST_ID=""
CLIENT_USER=""
AUTHORITY=""
SIGNING_CERT=""
AUTH_FACTORS=""
AUTH_LIFETIME="10"
DRY_RUN=0
REMOVE_PERMISSIONS=0

parse_args() {
	while [[ $# -gt 0 ]]; do
		case $1 in
			--host)
				HOST_ID="$2"
				shift 2
				;;
			--user)
				CLIENT_USER="$2"
				shift 2
				;;
			--authority)
				AUTHORITY="$2"
				shift 2
				;;
			--signing-cert)
				SIGNING_CERT="$2"
				shift 2
				;;
			--auth-factors)
				AUTH_FACTORS="$2"
				shift 2
				;;
			--auth-lifetime)
				AUTH_LIFETIME="$2"
				shift 2
				;;
			--code-signing-manager)
				CODE_SIGNING_MANAGER="$2"
				shift 2
				;;
			--dry-run)
				DRY_RUN=1
				shift
				;;
			--remove)
				REMOVE_PERMISSIONS=1
				shift
				;;
			--help)
				show_help
				exit 0
				;;
			*)
				echo "Unknown option $1." >&2
				echo "Run SetupClientPermissions.sh --help for the available options." >&2
				exit 1
				;;
		esac
	done
}

show_help() {
	cat << EOF
Usage: SetupClientPermissions.sh --host HOST_ID [options]

Grant a client permission to call CodeSigningManager/Command/SignFiles and
to use the selected certificates. Run MalterlibCloud --trust-host-id on the
client to get HOST_ID. Run this script where it can invoke CodeSigningManager.

With neither selector, the script grants CodeSigningManager/SignAll.
With --authority alone, it grants CodeSigningManager/Sign/<authority>/*
for all certificates under that authority. With both selectors, it grants
CodeSigningManager/Sign/<authority>/<cert>. The manager matches wildcards
in the grant. Use the same selectors with --remove to revoke that grant.
Other signing grants remain in place.

  --host HOST_ID               Identify the calling host (required).
  --user USER_ID               Limit the grant to this user on the host.
  --authority AUTHORITY        Select an authority name or pattern.
  --signing-cert CERT          Select a certificate name or pattern under --authority.
  --auth-factors FACTORS       Set authentication factors for both grants.
                               The default requires no factor. Use Password
                               for one factor, Password,U2F for either factor
                               or '[[Password,U2F]]' for both.
  --auth-lifetime MINUTES      Maximum age of cached authentication for these
                               grants with --auth-factors (default 10 minutes).
                               Use -1 to disable this age limit.
  --code-signing-manager PATH  Use this executable. The default is
                               /opt/Deploy/Malterlib_All/CodeSigningManager.
  --dry-run                    Print the commands without running them.
  --remove                     Remove just the selected signing permission.
                               Keep CodeSigningManager/Command/SignFiles.
                               Ignore --auth-factors and --auth-lifetime.
  --help                       Print this help and exit.

Preview a grant for one certificate, then omit --dry-run to apply it.

  ./SetupClientPermissions.sh --host SPkHzRrY5Eo5SAnG5 --dry-run \\
    --authority MalterlibRelease --signing-cert MalterlibReleaseSigning

Remove that grant with the same selectors.

  ./SetupClientPermissions.sh --host SPkHzRrY5Eo5SAnG5 --remove \\
    --authority MalterlibRelease --signing-cert MalterlibReleaseSigning
EOF
}

validate_args() {
	local errors=0

	if [[ -z "$HOST_ID" ]]; then
		echo "Specify the client host ID with --host." >&2
		errors=1
	fi

	if [[ -n "$SIGNING_CERT" && -z "$AUTHORITY" ]]; then
		echo "Specify --authority when using --signing-cert." >&2
		errors=1
	fi

	if [[ ! -x "$CODE_SIGNING_MANAGER" ]]; then
		echo "Cannot run $CODE_SIGNING_MANAGER. Check --code-signing-manager and the file permissions." >&2
		errors=1
	fi

	if [[ $errors -eq 1 ]]; then
		echo "" >&2
		echo "Run SetupClientPermissions.sh --help for the available options." >&2
		exit 1
	fi
}

format_auth_factors() {
	local factors="$1"

	if [[ "$factors" =~ ^\[.*\]$ ]]; then
		if [[ "$factors" =~ \".*\" ]]; then
			echo "$factors"
			return
		fi

		local result=""
		local in_word=false
		local current_word=""
		for (( i=0; i<${#factors}; i++ )); do
			local char="${factors:$i:1}"
			if [[ "$char" =~ [A-Za-z0-9_] ]]; then
				in_word=true
				current_word+="$char"
			else
				if [ "$in_word" = true ]; then
					result+="\"$current_word\""
					current_word=""
					in_word=false
				fi
				result+="$char"
			fi
		done
		if [ "$in_word" = true ]; then
			result+="\"$current_word\""
		fi
		echo "$result"
	elif [[ "$factors" == *","* ]]; then
		IFS=',' read -ra FACTOR_ARRAY <<< "$factors"
		local json_array="["
		local first=true
		for factor in "${FACTOR_ARRAY[@]}"; do
			factor=$(echo "$factor" | xargs)
			if [ "$first" = true ]; then
				json_array+="\"$factor\""
				first=false
			else
				json_array+=",\"$factor\""
			fi
		done
		json_array+="]"
		echo "$json_array"
	else
		echo "$factors"
	fi
}

run_command() {
	if [[ $DRY_RUN -eq 1 ]]; then
		echo "Would run$(printf ' %q' "$@")"
	else
		echo "Running$(printf ' %q' "$@")"
		"$@"
	fi
}

setup_permissions() {
	local permission_command="--trust-permission-add"
	if [[ $REMOVE_PERMISSIONS -eq 1 ]]; then
		permission_command="--trust-permission-remove"
	fi

	local sign_permission
	if [[ -n "$AUTHORITY" && -n "$SIGNING_CERT" ]]; then
		sign_permission="CodeSigningManager/Sign/${AUTHORITY}/${SIGNING_CERT}"
	elif [[ -n "$AUTHORITY" ]]; then
		sign_permission="CodeSigningManager/Sign/${AUTHORITY}/*"
	else
		sign_permission="CodeSigningManager/SignAll"
	fi

	local -a command=("$CODE_SIGNING_MANAGER" "$permission_command" --host "$HOST_ID")
	[[ -n "$CLIENT_USER" ]] && command+=(--user "$CLIENT_USER")

	if [[ -n "$AUTH_FACTORS" && $REMOVE_PERMISSIONS -eq 0 ]]; then
		command+=(--authentication-factors "$(format_auth_factors "$AUTH_FACTORS")" --max-lifetime "$AUTH_LIFETIME")
	fi

	echo "Client signing permissions"
	echo "Manager executable  $CODE_SIGNING_MANAGER"
	echo "Client host         $HOST_ID"
	[[ -n "$CLIENT_USER" ]] && echo "Client user         $CLIENT_USER"
	echo "Shared command      CodeSigningManager/Command/SignFiles"
	echo "Signing permission  $sign_permission"
	if [[ -n "$AUTH_FACTORS" && $REMOVE_PERMISSIONS -eq 0 ]]; then
		if [[ "$AUTH_LIFETIME" == "-1" ]]; then
			echo "Factors for grants  $AUTH_FACTORS (no cache age limit for these grants)"
		else
			echo "Factors for grants  $AUTH_FACTORS (cache age limit ${AUTH_LIFETIME} min)"
		fi
	fi
	[[ $REMOVE_PERMISSIONS -eq 1 ]] && echo "Operation           Remove the selected signing permission"
	echo ""

	if [[ $REMOVE_PERMISSIONS -eq 0 ]]; then
		run_command "${command[@]}" -- 'CodeSigningManager/Command/SignFiles'
	else
		echo "Keeping CodeSigningManager/Command/SignFiles for any other certificates this client may use."
	fi
	run_command "${command[@]}" -- "$sign_permission"

	echo ""
	if [[ $DRY_RUN -eq 1 ]]; then
		echo "Preview complete. No permission commands ran."
	else
		echo "Finished updating client permissions."
	fi
}

parse_args "$@"
validate_args
setup_permissions
