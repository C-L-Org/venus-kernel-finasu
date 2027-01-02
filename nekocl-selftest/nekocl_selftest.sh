#!/system/bin/sh
# nekocl_selftest.sh - user-space driver for nekocl_selftest.ko (Neko-CL 5.4)
# Usage: sh nekocl_selftest.sh /path/to/nekocl_selftest.ko
# Run as root (su -c 'sh nekocl_selftest.sh ...').

KO="${1:-/data/local/tmp/nekocl_selftest.ko}"
MOD="nekocl_selftest"

echo "=================================================="
echo " Neko-CL kernel module self-test"
echo "=================================================="
echo "running kernel : $(uname -r)"
echo "proc version   : $(cat /proc/version)"
echo "ko file        : $KO"
if [ ! -f "$KO" ]; then
    echo "ERROR: ko not found: $KO"
    exit 2
fi
echo "--- ko metadata (modinfo) ---"
modinfo "$KO" 2>/dev/null || strings "$KO" | grep -E 'vermagic=|description=|author=|version='

echo
echo "--- [1/6] insmod ---"
insmod "$KO" param_int=42 param_str=hello param_bool=1 2>&1
RC=$?
echo "insmod rc=$RC"
if [ "$RC" -ne 0 ]; then
    echo "!! insmod FAILED: rc=$RC"
    echo "--- dmesg tail ---"
    dmesg | tail -30
    echo
    echo "Hints:"
    echo " - 'version magic ... should be ...'  -> ko vermagic != running kernel"
    echo " - 'disagrees about version of symbol ...' -> MODVERSIONS CRC mismatch"
    echo " - 'invalid module format' / ENOEXEC -> wrong arch or corrupt ko"
    echo " - 'Operation not permitted' -> SELinux / module loading blocked"
    exit 1
fi

echo
echo "--- [2/6] loaded module list ---"
grep "$MOD" /proc/modules || echo "WARN: module not listed in /proc/modules"
lsmod | head -5

echo
echo "--- [3/6] /proc/nekocl_selftest ---"
cat /proc/nekocl_selftest 2>&1

echo
echo "--- [4/6] sysfs + misc device + module params ---"
echo "sysfs summary:"
cat /sys/kernel/nekocl_selftest/summary 2>&1 | tail -2
echo "misc node:"
ls -l /dev/nekocl_selftest 2>&1
echo "params (/sys/module/$MOD/parameters/):"
for p in param_int param_str param_bool; do
    printf '  %s = %s\n' "$p" "$(cat /sys/module/$MOD/parameters/$p 2>/dev/null)"
done

echo
echo "--- [5/6] dmesg (module messages) ---"
dmesg | grep -E "nekocl_selftest" | tail -10

echo
echo "--- [6/6] rmmod (unload test) ---"
rmmod "$MOD" 2>&1
RC=$?
echo "rmmod rc=$RC"
if [ -e /proc/nekocl_selftest ]; then
    echo "FAIL: /proc/nekocl_selftest still exists after rmmod"
else
    echo "OK: /proc/nekocl_selftest removed"
fi
if grep -q "$MOD" /proc/modules; then
    echo "FAIL: module still listed in /proc/modules"
else
    echo "OK: module removed from /proc/modules"
fi
echo "dmesg tail after rmmod:"
dmesg | grep -E "nekocl_selftest" | tail -5

echo
if [ "$RC" -eq 0 ]; then
    echo "== RESULT: insmod + rmmod OK =="
else
    echo "== RESULT: unload FAILED (rc=$RC) =="
fi
exit "$RC"
