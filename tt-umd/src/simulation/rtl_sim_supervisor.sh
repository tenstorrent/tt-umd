#!/bin/sh
# SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
#
# SPDX-License-Identifier: Apache-2.0

# Supervises an RTL simulator launcher for RtlSimSession, which embeds this script at build time and
# runs it with sh -c, in a session of its own.
#
# Usage: rtl_sim_supervisor.sh <run.sh> <grace seconds>, with fd 3 one end of a socket whose other end
# only the UMD process holds, so the kernel closes it however that process ends.
#
# Runs run.sh and exits with its status. If fd 3 closes without the line "clean", nothing will tell the
# simulator to exit, so the watcher stops run.sh's whole process group: SIGTERM, then SIGKILL once
# run.sh has ended or <grace seconds> later.
#
# run.sh runs in the foreground, since a non-interactive shell starts a background job with SIGINT and
# SIGQUIT ignored. This shell catches SIGTERM, rather than ignoring it, to outlive the group's SIGTERM
# and keep waiting for run.sh, which still starts with SIGTERM at its default.

trap : TERM
(
    read -r end <&3
    [ "$end" = clean ] && exit 0
    trap '' TERM
    kill -s TERM -- -$$
    waited=0
    while [ "$waited" -lt "$2" ] && kill -0 $$ 2>/dev/null; do
        sleep 1
        waited=$((waited + 1))
    done
    kill -s KILL -- -$$
) &
watcher=$!
exec 3<&-
"$1" 3<&-
status=$?
kill "$watcher" 2>/dev/null
exit "$status"
