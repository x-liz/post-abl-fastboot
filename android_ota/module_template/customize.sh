#!/system/bin/sh
SKIPUNZIP=0

ui_print "- Installing PABL-FB OTA Bridge"

set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/bin/pabld" 0 0 0755
set_perm "$MODPATH/bin/pabl_ue_shim" 0 2000 0755 u:object_r:update_engine_exec:s0
set_perm "$MODPATH/lib64/libpabl_ue_hook.so" 0 0 0644 u:object_r:system_lib_file:s0
for _sh in hotinstall.sh post-fs-data.sh service.sh uninstall.sh; do
    if [ -f "$MODPATH/$_sh" ]; then
        set_perm "$MODPATH/$_sh" 0 0 0755
    fi
done
if [ -d "$MODPATH/plugins" ]; then
    for _pdir in "$MODPATH/plugins"/*; do
        [ -d "$_pdir" ] || continue
        set_perm "$_pdir" 0 0 0755
        for _pf in "$_pdir"/*.sh; do
            if [ -f "$_pf" ]; then
                set_perm "$_pf" 0 0 0755
            fi
        done
        if [ -f "$_pdir/plugin.conf" ]; then
            _pentry="$(sed -n 's/^entry=//p' "$_pdir/plugin.conf" 2>/dev/null | head -n 1 | tr -d '\r\n')"
            if [ -n "$_pentry" ] && [ -f "$_pdir/$_pentry" ]; then
                set_perm "$_pdir/$_pentry" 0 0 0755
            fi
        fi
    done
fi

OTA_CHECK_OUT="$("$MODPATH/bin/pabld" ota-check 2>&1)"
OTA_CHECK_RC=$?
if [ "$OTA_CHECK_RC" -eq 2 ]; then
    ui_print "! Installation rejected: OTA is active or pending reboot ($OTA_CHECK_OUT)"
    abort "Please finish/cancel the OTA and reboot before installing or updating PABL-FB OTA Bridge."
fi

mkdir -p /data/adb/pabl_ota/pinned \
         /data/adb/pabl_ota/stock/slot_a \
         /data/adb/pabl_ota/stock/slot_b \
         /data/adb/pabl_ota/work \
         /data/adb/pabl_ota/logs \
         /data/adb/pabl_ota/logs/plugins \
         /data/adb/pabl_ota/plugins \
         /data/adb/pabl_ota/plugin_overrides \
         /data/adb/pabl_ota/plugin_data

if [ ! -f /data/adb/pabl_ota/config.conf ]; then
    cat <<'EOF' > /data/adb/pabl_ota/config.conf
# Comma-separated partitions to shadow on active slot and backfill from pinned/ on target slot.
# Note: init_boot is auto-archived on OTA and patched via ksud boot-patch --ota --kmi <kmi> --flash.
pinned_partitions=abl,xbl
# Require OEM AVB public key SHA-256 continuity on boot_<target> before migration (FBE safety).
check_oem_pubkey=1
# Set to 1 to install /data/adb/pabl_ota/pinned/pabl_fb.img instead of copying front PABL-FB from active slot.
use_pinned_pabl_fb=0
# Automatically run `ksud boot-patch --ota --kmi <kmi> --flash` during OTA migration (fail-closed).
ksud_patch_ota=1
# Automatically export stock init_boot via ksud boot-restore into RO shadow baseline when missing (non-destructive).
ksud_restore_init_boot=1
# KMI version passed to ksud boot-patch (`auto` uses `ksud boot-info current-kmi` / uname, e.g. android15-6.6).
ksud_kmi=auto
# Update manifest JSON URL checked by the minimal WebUI.
update_manifest_url=https://raw.githubusercontent.com/WASDDestroy/post-abl-fastboot/main/update.json
# Device identifier for multi-device update.json matching and built-in GPT hole presets (`auto` uses ro.product.device / ro.product.model).
device_id=auto
# LUN4 GPT holes: `auto` (built-in presets on mojito/TB522FU, haotian/2410DPN6CC, dada/24129PN74C, and fuxi/2211133C; disabled elsewhere), `none`, `tb522`, `haotian`, `dada`, `fuxi`, or `name:first_lba:num_lbas[:selinux_ctx],...`.
gpt_holes=auto
EOF
elif grep -q '^update_manifest_url=.*raw\.githubusercontent\.com/WASDDestroy/tb522fu-edk2-bootloader/' /data/adb/pabl_ota/config.conf 2>/dev/null; then
    sed -i 's|raw\.githubusercontent\.com/WASDDestroy/tb522fu-edk2-bootloader/|raw.githubusercontent.com/WASDDestroy/post-abl-fastboot/|g' /data/adb/pabl_ota/config.conf
    ui_print "- Migrated legacy update_manifest_url to WASDDestroy/post-abl-fastboot"
fi

rm -f /data/adb/pabl_ota/last_error.txt

ui_print "- Capturing working NO_AVB abl/xbl from active slot into pinned/..."
if PABL_MODULE_PROP="$MODPATH/module.prop" "$MODPATH/bin/pabld" capture-pinned; then
    ui_print "- Full OTA is ready immediately (target slot self-heals to CLEAN stock after 1st Full OTA)."
else
    ui_print "! Warning: capture-pinned could not run in installer; daemon will retry at boot."
    PABL_MODULE_PROP="$MODPATH/module.prop" "$MODPATH/bin/pabld" update-prop 2>/dev/null || true
fi

ui_print "- Data directory ready: /data/adb/pabl_ota"
ui_print "- For immediate Incremental OTA on the current OS build, import genuine unmodified stock abl/xbl via:"
ui_print "  pabld init-baseline --stock-abl <clean_abl.img> --stock-xbl <clean_xbl.img>"
ui_print "- Do NOT dump replaced live partitions into stock/ (pabld refuses dirty baselines)."

read_arch_ver() {
    sed -n 's/^archVer=//p' "$1" 2>/dev/null | head -n 1 | tr -d '\r\n '
}

files_identical() {
    [ -f "$1" ] && [ -f "$2" ] || return 1
    if command -v cmp >/dev/null 2>&1; then
        cmp -s "$1" "$2"
        return $?
    fi
    if command -v sha256sum >/dev/null 2>&1; then
        _h1="$(sha256sum "$1" 2>/dev/null | awk '{print $1}')"
        _h2="$(sha256sum "$2" 2>/dev/null | awk '{print $1}')"
        [ -n "$_h1" ] && [ "$_h1" = "$_h2" ]
        return $?
    fi
    return 1
}

OLD_MODDIR="/data/adb/modules/pabl_ota_bridge"
RUN_DIR="/dev/pabl_ota"
HOT_REASON=""

if [ "${KSU_HAS_HOT_INSTALL:-}" != "true" ]; then
    HOT_REASON="manager does not support hot install"
elif [ ! -f "$OLD_MODDIR/module.prop" ]; then
    HOT_REASON="first installation"
elif [ -e "$OLD_MODDIR/disable" ] || [ -e "$OLD_MODDIR/remove" ] || [ -e "$OLD_MODDIR/update" ]; then
    HOT_REASON="module disabled, pending removal, or pending update"
elif [ ! -S "$RUN_DIR/pabld.sock" ]; then
    HOT_REASON="daemon not active in current boot"
else
    NEW_ARCH="$(read_arch_ver "$MODPATH/module.prop")"
    OLD_ARCH="$(read_arch_ver "$OLD_MODDIR/module.prop")"
    RUN_ARCH="$(tr -d '\r\n ' < "$RUN_DIR/arch_ver" 2>/dev/null || true)"
    if [ -z "$NEW_ARCH" ] || [ "$NEW_ARCH" != "$OLD_ARCH" ] || [ "$NEW_ARCH" != "$RUN_ARCH" ]; then
        HOT_REASON="archVer changed (running=$RUN_ARCH installed=$OLD_ARCH new=$NEW_ARCH)"
    elif ! files_identical "$OLD_MODDIR/sepolicy.rule" "$MODPATH/sepolicy.rule"; then
        HOT_REASON="sepolicy.rule changed"
    fi
fi

if [ -z "$HOT_REASON" ]; then
    ui_print "- Requesting KernelSU hot install (archVer=$NEW_ARCH, no reboot required)"
    export MODULE_HOT_INSTALL_REQUEST=true
    export MODULE_HOT_RUN_SCRIPT=hotinstall.sh
else
    ui_print "- Cold install selected (reboot required: $HOT_REASON)"
fi
