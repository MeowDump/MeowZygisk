#!/system/bin/sh

DEBUG=@DEBUG@

if [ "$DEBUG" = true ]; then
set -e
fi

MODDIR=${0%/*}

if [ "$ZYGISK_ENABLED" ]; then
  sed -i "s|^description=|description=[❌ Disable Magisk's built-in Zygisk] |" "$MODDIR/module.prop"

  exit 0
fi

cd "$MODDIR"

# INFO: Records an event for the WebUI (see post-fs-data.sh).
rz_event() {
  [ -d /data/adb/rezygisk ] && echo "$1 $2" >> /data/adb/rezygisk/events 2>/dev/null
  return 0
}

# INFO: Meow Wheel edits the property area directly and targets the Android 11+ layout; it crashed
#       (SIGBUS) on Android 10, so it is skipped there.
SDK_INT="$(getprop ro.build.version.sdk)"
if [ -n "$SDK_INT" ] && [ "$SDK_INT" -lt 30 ] 2>/dev/null; then
  log -p w -t "Meow Wheel" "Skipped: unsupported on Android SDK $SDK_INT"
  rz_event wheel_skipped "sdk=$SDK_INT"
elif [ ! -f "/data/adb/treat_wheel/disabled" ]; then
  # INFO: The primary ABI is used rather than the kernel's, as 64-bit kernels may run a 32-bit-only userspace
  case "$(getprop ro.product.cpu.abi)" in
    arm64-v8a) WHEEL_ARCH=arm64-v8a ;;
    armeabi-v7a|armeabi) WHEEL_ARCH=armeabi-v7a ;;
    x86_64) WHEEL_ARCH=x86_64 ;;
    x86) WHEEL_ARCH=x86 ;;
    *)
      case "$(uname -m)" in
        aarch64|arm64) WHEEL_ARCH=arm64-v8a ;;
        armv7l|armv8l|arm) WHEEL_ARCH=armeabi-v7a ;;
        x86_64|amd64) WHEEL_ARCH=x86_64 ;;
        i686|i386|x86) WHEEL_ARCH=x86 ;;
        *) WHEEL_ARCH= ;;
      esac
      ;;
  esac

  WHEEL_BINARY="$MODDIR/meow-wheel/cmd/$WHEEL_ARCH/treat-wheel"
  if [ -n "$WHEEL_ARCH" ] && [ -x "$WHEEL_BINARY" ]; then
    (
      rc=0
      "$WHEEL_BINARY" || rc=$?
      [ "$rc" -eq 0 ] || rz_event wheel_crashed "code=$rc"
    ) &
  else
    log -p e -t "Meow Wheel" "No compatible treat-wheel binary for $(uname -m)"
    rz_event wheel_missing "arch=$(uname -m)"
  fi
fi

if [ "$(which magisk)" ]; then
  for file in ../*; do
    if [ -d "$file" ] && [ -d "$file/zygisk" ] && ! [ -f "$file/disable" ]; then
      if [ -f "$file/service.sh" ]; then
        cd "$file"
        log -p i -t "zygisk-sh" "Manually trigger service.sh for $file"
        sh "$(realpath ./service.sh)" &
        cd "$MODDIR"
      fi
    fi
  done
fi

exit 0
