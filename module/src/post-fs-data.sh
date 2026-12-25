#!/system/bin/sh

DEBUG=@DEBUG@

if [ "$DEBUG" = true ]; then
set -e
fi

MODDIR=${0%/*}
if [ "$ZYGISK_ENABLED" ]; then
  exit 0
fi

cd "$MODDIR"

rm -f /data/adb/treat_wheel/status

create_sys_perm() {
  mkdir -p "$1"
  chmod 555 "$1"
  chcon u:object_r:system_file:s0 "$1"
}

export TMP_PATH=/data/adb/rezygisk
rm -rf "$TMP_PATH"

create_sys_perm $TMP_PATH

if [ "$DEBUG" = true ]; then
  touch "$TMP_PATH/debugging"
fi

sh /data/adb/post-fs-data.d/rezygisk.sh || log -p w -t "zygisk-sh" "Unable to reset module.prop"

# INFO: Utilize the one with the biggest output, as some devices with Tango have the full list
#         in ro.product.cpu.abilist but others only have a subset there, and the full list in
#         ro.system.product.cpu.abilist
CPU_ABIS_PROP1=$(getprop ro.system.product.cpu.abilist)
CPU_ABIS_PROP2=$(getprop ro.product.cpu.abilist)

if [ "${#CPU_ABIS_PROP2}" -gt "${#CPU_ABIS_PROP1}" ]; then
  CPU_ABIS=$CPU_ABIS_PROP2
else
  CPU_ABIS=$CPU_ABIS_PROP1
fi

case ",$CPU_ABIS," in
  *,arm64-v8a,*|*,x86_64,*) ./bin/zygisk-ptrace64 monitor & ;;
  # INFO: Device is 32-bit only
  *) ./bin/zygisk-ptrace32 monitor & ;;
esac

# INFO: Started after the monitor, so slow scripts of other modules cannot delay it past Zygote's start
if [ "$(which magisk)" ]; then
  for file in ../*; do
    if [ -d "$file" ] && [ -d "$file/zygisk" ] && ! [ -f "$file/disable" ]; then
      if [ -f "$file/post-fs-data.sh" ]; then
        cd "$file"
        log -p i -t "zygisk-sh" "Manually trigger post-fs-data.sh for $file"
        sh "$(realpath ./post-fs-data.sh)" || log -p w -t "zygisk-sh" "post-fs-data.sh of $file failed"
        cd "$MODDIR"
      fi
    fi
  done
fi

exit 0
