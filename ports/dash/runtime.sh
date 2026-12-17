#!/bin/dash.elf

set -u
result=script
count=0
for item in alpha beta; do
    count=$((count + 1))
done
test "$count" -eq 2

shell_function() {
    printf '%s-%s\n' "$1" "$result"
}
shell_function real

if test -r /usr/share/dash/runtime.sh && test -x /bin/dash.elf; then
    echo permissions-ok
fi

cd /usr/share/dash
set -- runtime.*
test "$1" = runtime.sh

umask 0027
umask
times
/bin/dash.elf -c "echo script-external"
echo script-done
