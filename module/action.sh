#!/bin/sh

PATH=/data/adb/ap/bin:/data/adb/ksu/bin:/data/adb/magisk:/data/data/com.termux/files/usr/bin:$PATH
MODDIR=/data/adb/modules/playintegrityfix
# seconds to wait for a volume key before leaving an already-current build alone
FORCE_TIMEOUT=5
version=$(grep "^version=" $MODDIR/module.prop | sed 's/version=//g')

# lets try to use tmpfs for processing
TEMPDIR="$MODDIR/temp" #fallback
[ -w /sbin ] && TEMPDIR="/sbin/playintegrityfix"
[ -w /debug_ramdisk ] && TEMPDIR="/debug_ramdisk/playintegrityfix"
[ -w /dev ] && TEMPDIR="/dev/playintegrityfix"
mkdir -p "$TEMPDIR"
cd "$TEMPDIR"

echo "[+] PlayIntegrityFix $version"
echo "[+] $(basename "$0")"
printf "\n\n"

# PIF relies on a hardware-attestation backend (TrickyStore or TEESimulator)
# for the key attestation verdict; warn early if neither is installed.
tee_active() {
	[ -d "$1" ] && [ ! -f "$1/disable" ] && [ ! -f "$1/remove" ]
}
if ! tee_active /data/adb/modules/tricky_store && ! tee_active /data/adb/modules/teesim; then
	echo "[!] Neither TrickyStore nor TEESimulator is installed."
	echo "[!] Key attestation will not be spoofed and Play Integrity may fail."
	echo "[!] Please install one of them."
	printf "\n"
fi

sleep_pause() {
	# APatch and KernelSU needs this
	# but not KSU_NEXT, MMRL
	if [ -z "$MMRL" ] && [ -z "$KSU_NEXT" ] && { [ "$KSU" = "true" ] || [ "$APATCH" = "true" ]; }; then
		sleep 5
	fi
}

download_fail() {
	dl_domain=$(echo "$1" | awk -F[/:] '{print $4}')
	echo "$1" | grep -q "\.zip$" && return
	# Clean up on download fail
	rm -rf "$TEMPDIR"
	ping -c 1 -W 5 "$dl_domain" > /dev/null 2>&1 || {
		echo "[!] Unable to connect to $dl_domain, please check your internet connection and try again"
		sleep_pause
		exit 1
	}
	conflict_module=$(ls /data/adb/modules | grep busybox)
	for i in $conflict_module; do 
		echo "[!] Please remove $conflict_module and try again." 
	done
	echo "[!] download failed!"
	echo "[x] bailing out!"
	sleep_pause
	exit 1
}

# key_pressed <seconds>: true if a volume key is pressed within the window.
# getevent must exit on its own for its output to reach us, so ask it for a
# single event at a time rather than killing a long-running one: a buffered
# getevent that is timed out never flushes what it read. One event may well be
# the EV_SYN that follows a key, or something the touchscreen sent, so keep
# reading until the window is over instead of judging on the first one.
key_pressed() {
	command -v getevent > /dev/null 2>&1 || return 1
	command -v timeout > /dev/null 2>&1 || return 1

	end=$(( $(date +%s) + $1 ))
	while [ "$(date +%s)" -lt "$end" ]; do
		case "$(timeout 2 getevent -lqc 1 2>/dev/null)" in
			*KEY_VOLUME*) return 0 ;;
		esac
	done
	return 1
}

# A number in 0..$1-1, for picking a build nobody else is picking too.
rand() {
	r="$(od -An -N2 -tu2 < /dev/urandom 2>/dev/null | tr -d ' ')"
	[ -n "$r" ] || r=$$
	echo $(( r % $1 ))
}

download() { busybox wget -T 10 --no-check-certificate -qO - "$1" > "$2" || download_fail "$1"; }
if command -v curl > /dev/null 2>&1; then
	download() { curl --connect-timeout 10 -s "$1" > "$2" || download_fail "$1"; }
fi

# Get latest Pixel Beta information. The page links a release either absolutely or
# as a bare path, and the newest one is currently relative: matching only absolute
# links silently reads the PREVIOUS release's page, so match the path and take the
# highest version number rather than the highest string.
download https://developer.android.com/about/versions PIXEL_VERSIONS_HTML
BETA_VERSION=$(grep -oE '/about/versions/[0-9]+' PIXEL_VERSIONS_HTML | grep -oE '[0-9]+$' | sort -run | head -n1)
if [ -z "$BETA_VERSION" ]; then
	download_fail "https://developer.android.com/about/versions"
fi
echo "- Latest Android release: $BETA_VERSION"
download "https://developer.android.com/about/versions/$BETA_VERSION" PIXEL_BETA_HTML

# Get Factory Image information, specifically for the QPR (Quarterly Platform Release) build
FI_PATH="$(grep -o 'href=".*download.*"' PIXEL_BETA_HTML | grep 'qpr' | cut -d\" -f2 | head -n1)"
if [ -z "$FI_PATH" ]; then
	# Without this the download below would fetch the site root, which answers 200
	# and parses into an empty device list.
	echo "[!] No QPR factory image link on the Android $BETA_VERSION page"
	download_fail "https://developer.android.com/about/versions/$BETA_VERSION"
fi
download "https://developer.android.com$FI_PATH" PIXEL_FI_HTML

# Extract device information
MODEL_LIST="$(grep -A1 'tr id=' PIXEL_FI_HTML | grep 'td' | sed 's;.*<td>\(.*\)</td>.*;\1;')"
PRODUCT_LIST="$(grep -o 'tr id="[^"]*"' PIXEL_FI_HTML | awk -F\" '{print $2 "_beta"}')"

# An empty list is one empty line to wc, so both counts are 1 and the equality test
# below would pass a list with nothing in it.
if [ -z "$MODEL_LIST" ] || [ -z "$PRODUCT_LIST" ]; then
	echo "[!] No devices listed on the factory image page, using Pixel 6 fallback"
	MODEL_LIST="Pixel 6"
	PRODUCT_LIST="oriole_beta"
elif [ "$(echo "$MODEL_LIST" | wc -l)" -ne "$(echo "$PRODUCT_LIST" | wc -l)" ]; then
	echo "[!] MODEL_LIST and PRODUCT_LIST have different lengths, using Pixel 6 fallback"
	MODEL_LIST="Pixel 6"
	PRODUCT_LIST="oriole_beta"
fi

echo "- Crawling Android Flash Tool for latest Pixel build info ..."
download "https://flash.android.com/" PIXEL_FLASH_HTML
API_KEY="$(grep -o '<body data-client-config=.*' PIXEL_FLASH_HTML | cut -d\; -f2 | cut -d\& -f1)"

# Every build currently offered for one product, written to the file named by
# $2. A _beta product answers with every active pre-release track interleaved
# (the rolling Canary channel, plus one Beta/QPR track per Android release
# still supported); the bare product (no _beta suffix) answers with the
# finalized/stable track instead, which keeps moving long after a device ages
# out of the Beta program and its _beta track goes stale.
fetch_builds() {
	api_url="https://content-flashstation-pa.googleapis.com/v1/builds?product=$1&key=$API_KEY"
	if command -v curl > /dev/null 2>&1; then
		curl --connect-timeout 10 -s -H "Referer: https://flash.android.com" "$api_url" > "$2"
	else
		busybox wget -T 10 --no-check-certificate --header "Referer: https://flash.android.com" -qO - "$api_url" > "$2"
	fi
}

# Scans the JSON file named by $1 for its newest build entry and sets
# id/incremental/fp_codename (id is left empty if nothing usable was found).
# A pre-release entry carries previewMetadata.id, e.g. "cinnamonbun-qpr2-beta6.1"
# or "canary-202609": its leading token is the codename the on-device
# fingerprint uses in place of a version number. A finalized/stable entry has
# no previewMetadata at all, only a plain "version" like "17.0.0": there the
# fingerprint's release field is just the version number, "17".
pick_newest_build() {
	id=""; incremental=""; fp_codename=""
	best_e_date=-1
	best_e_incr=-1

	# One "id|buildId|trackId|version" line per build entry: buildId always
	# opens a new entry, so flush the previous one when we see it again.
	entries="$(awk '
		/"buildId": "/ {
			if (rc != "") print rc "|" bid "|" tid "|" ver
			bid=$0; sub(/.*"buildId": "/, "", bid); sub(/".*/, "", bid)
			rc=""; tid=""; ver=""
			next
		}
		/"releaseCandidateName": "/ {
			rc=$0; sub(/.*"releaseCandidateName": "/, "", rc); sub(/".*/, "", rc)
			next
		}
		/"id": "/ {
			if (tid == "") { tid=$0; sub(/.*"id": "/, "", tid); sub(/".*/, "", tid) }
			next
		}
		/"version": "/ {
			if (ver == "") { ver=$0; sub(/.*"version": "/, "", ver); sub(/".*/, "", ver) }
			next
		}
		END { if (rc != "") print rc "|" bid "|" tid "|" ver }
	' "$1")"

	count2=$(echo "$entries" | grep -c .)
	e=0
	while [ "$e" -lt "$count2" ]; do
		e=$((e + 1))
		line="$(echo "$entries" | sed -n "${e}p")"
		cand_id="${line%%|*}"; line="${line#*|}"
		cand_incr="${line%%|*}"; line="${line#*|}"
		cand_track="${line%%|*}"; line="${line#*|}"
		cand_ver="$line"

		cand_date=$(echo "$cand_id" | cut -d. -f2)
		case "$cand_date$cand_incr" in
			'' | *[!0-9]*) continue ;;
		esac

		e_better=0
		if [ "$cand_date" -gt "$best_e_date" ]; then
			e_better=1
		elif [ "$cand_date" -eq "$best_e_date" ] && [ "$cand_incr" -gt "$best_e_incr" ]; then
			e_better=1
		fi
		[ "$e_better" = 0 ] && continue

		best_e_date="$cand_date"
		best_e_incr="$cand_incr"
		id="$cand_id"
		incremental="$cand_incr"
		if [ -n "$cand_track" ]; then
			fp_codename="$(echo "$cand_track" | cut -d- -f1 | awk '{ if (tolower($0) == "canary") print "CANARY"; else print toupper(substr($0,1,1)) substr($0,2) }')"
		else
			fp_codename="$(echo "$cand_ver" | cut -d. -f1)"
		fi
	done
}

CURRENT_DEVICE="$(getprop ro.product.device)"
# oriole and oriole_beta are the same physical device: a beta-enrolled build
# can report either spelling in ro.product.device, so strip the suffix before
# ever comparing against a product's (always "_beta"-suffixed) device name.
CURRENT_DEVICE="${CURRENT_DEVICE%_beta}"
CURRENT_FINGERPRINT="$(getprop ro.build.fingerprint)"

# Rank every device of this release by build recency and only then by whether
# it is the device we are running on: not every Pixel gets a build in every
# drop, so a stale fingerprint of the right device would be worse than a
# fresh one of another Pixel.
echo "- Collecting builds ..."
count=$(echo "$PRODUCT_LIST" | wc -l)
BEST_DATE=-1
BEST_INCREMENTAL=-1
BEST_MATCH=0
# A build drop usually ships the very same build to every Pixel, so scanning
# from a random offset keeps users of unlisted devices from all landing on the
# same fingerprint while equally recent builds still win over older ones.
start=$(( $$ % count ))
n=0
: > CANDIDATES
while [ "$n" -lt "$count" ]; do
	idx=$(( (start + n) % count + 1 ))
	n=$((n + 1))

	product=$(echo "$PRODUCT_LIST" | sed -n "${idx}p")
	model=$(echo "$MODEL_LIST" | sed -n "${idx}p")
	device=$(echo "$product" | sed 's/_beta$//')

	# honour a device forced through the environment
	if [ -n "$PRODUCT" ] && [ "$PRODUCT" != "$product" ]; then
		continue
	fi

	# Query both tracks: the _beta product (pre-release) and the bare product
	# (stable). Whichever is newer for this device wins - a device that has
	# aged out of the Beta program only gets fresh builds on the bare one.
	fetch_builds "$device" STABLE_JSON
	fetch_builds "$product" BETA_JSON

	pick_newest_build STABLE_JSON
	s_id="$id"; s_incr="$incremental"; s_fpc="$fp_codename"
	s_date=-1
	[ -n "$s_id" ] && s_date=$(echo "$s_id" | cut -d. -f2)

	pick_newest_build BETA_JSON
	b_id="$id"; b_incr="$incremental"; b_fpc="$fp_codename"
	b_date=-1
	[ -n "$b_id" ] && b_date=$(echo "$b_id" | cut -d. -f2)

	if [ -n "$s_id" ] && { [ -z "$b_id" ] || [ "$s_date" -ge "$b_date" ]; }; then
		id="$s_id"; incremental="$s_incr"; fp_codename="$s_fpc"; fp_product="$device"
	elif [ -n "$b_id" ]; then
		id="$b_id"; incremental="$b_incr"; fp_codename="$b_fpc"; fp_product="$product"
	else
		id=""; incremental=""; fp_codename=""; fp_product=""
	fi

	if [ -z "$id" ] || [ -z "$incremental" ]; then
		echo "  $model ($product): no build offered"
		continue
	fi

	# BP41.250916.012 -> 250916, the build date and our recency key
	build_date=$(echo "$id" | cut -d. -f2)
	# 250916 -> 2025-09, the month our security-patch lookup below keys on
	patch_ym="20$(echo "$build_date" | cut -c1-2)-$(echo "$build_date" | cut -c3-4)"

	match=0
	[ "$device" = "$CURRENT_DEVICE" ] && match=1
	[ "$match" = 1 ] && echo "  $model ($fp_product): $id (this device)" || echo "  $model ($fp_product): $id"

	# Keep every usable build around, not just the winner: if the winner turns
	# out to be the build we already run, one of these is picked instead.
	echo "google/$fp_product/$device:$fp_codename/$id/$incremental:user/release-keys|$model|$id|$patch_ym" >> CANDIDATES

	better=0
	if [ "$build_date" -gt "$BEST_DATE" ]; then
		better=1
	elif [ "$build_date" -eq "$BEST_DATE" ]; then
		if [ "$match" -gt "$BEST_MATCH" ]; then
			better=1
		elif [ "$match" -eq "$BEST_MATCH" ] && [ "$incremental" -gt "$BEST_INCREMENTAL" ]; then
			better=1
		fi
	fi
	[ "$better" = 0 ] && continue

	BEST_DATE="$build_date"
	BEST_INCREMENTAL="$incremental"
	BEST_MATCH="$match"
	MODEL="$model"
	PRODUCT_PICK="$fp_product"
	DEVICE="$device"
	ID="$id"
	INCREMENTAL="$incremental"
	PATCH_YM="$patch_ym"
	FP_CODENAME="$fp_codename"
done

if [ -z "$ID" ]; then
	download_fail "https://content-flashstation-pa.googleapis.com"
fi

PRODUCT="$PRODUCT_PICK"
FINGERPRINT="google/$PRODUCT/$DEVICE:$FP_CODENAME/$ID/$INCREMENTAL:user/release-keys"
printf "\n"
if [ "$BEST_MATCH" = 1 ]; then
	echo "- Picked $MODEL ($PRODUCT), the newest build of this very device"
else
	echo "- Picked $MODEL ($PRODUCT), the newest build available"
fi

# The picked build is the one this device already runs, so there would be
# nothing left to spoof. Offer a way out before standing down: a volume key
# pressed during the next few seconds swaps in a random one of the other builds
# we just collected, for users who would rather report anything but their own
# device. PIF_FORCE=1 does the same without waiting for a key.
if [ "$FINGERPRINT" = "$CURRENT_FINGERPRINT" ]; then
	echo "- This device already runs $ID"

	ALTERNATIVES="$(grep -vF "$CURRENT_FINGERPRINT" CANDIDATES)"
	alt_count="$(echo "$ALTERNATIVES" | grep -c .)"
	forced=0
	if [ "$alt_count" = 0 ]; then
		echo "- No other build was offered by this drop"
	elif [ "$PIF_FORCE" = 1 ]; then
		forced=1
	else
		echo "- Press a volume key within ${FORCE_TIMEOUT}s to spoof another Pixel anyway ..."
		key_pressed "$FORCE_TIMEOUT" && forced=1
	fi

	if [ "$forced" = 1 ]; then
		line="$(echo "$ALTERNATIVES" | sed -n "$(( $(rand "$alt_count") + 1 ))p")"
		FINGERPRINT="${line%%|*}"; line="${line#*|}"
		MODEL="${line%%|*}"; line="${line#*|}"
		ID="${line%%|*}"
		PATCH_YM="${line##*|}"
		echo "- Forcing $MODEL: $ID"
	fi
fi

if [ "$FINGERPRINT" = "$CURRENT_FINGERPRINT" ]; then
	# The device genuinely is that build: spoofing would only stack a fake, and
	# therefore detectable, layer on top of props that already pass as they are.
	echo "- Nothing to spoof, leaving the module unconfigured"
	# An earlier run may have left a now stale fingerprint behind, which would
	# keep being spoofed; without a pif.json the module simply stands down.
	rm -f /data/adb/pif.json
else
	download "https://source.android.com/docs/security/bulletin/pixel" PIXEL_SECBULL_HTML
	SECURITY_PATCH="$(grep "<td>$PATCH_YM" PIXEL_SECBULL_HTML | sed 's;.*<td>\(.*\)</td>;\1;')"
	if [ -z "$SECURITY_PATCH" ] && [ -n "$PATCH_YM" ]; then
		SECURITY_PATCH="${PATCH_YM}-05"
	fi

	# Validate required field to prevent empty pif.json
	if [ -z "$SECURITY_PATCH" ]; then
		download_fail "https://source.android.com"
	fi

	echo "- Dumping values to pif.json ..."
	# RELEASE is not in the fingerprint: its fourth field is release_or_codename,
	# which on a pre-release build reads a codename like $FP_CODENAME while
	# ro.build.version.release reads the number we already looked up.
	cat <<EOF | tee pif.json
{
  "FINGERPRINT": "$FINGERPRINT",
  "MANUFACTURER": "Google",
  "MODEL": "$MODEL",
  "RELEASE": "$BETA_VERSION",
  "SECURITY_PATCH": "$SECURITY_PATCH"
}
EOF

	cat "$TEMPDIR/pif.json" > /data/adb/pif.json
	echo "- new pif.json saved to /data/adb/pif.json"
fi

echo "- Cleaning up ..."
rm -rf "$TEMPDIR"

for i in $(busybox pidof com.google.android.gms.unstable); do
	echo "- Killing pid $i"
	kill -9 "$i"
done

echo "- Done!"
sleep_pause
