#!/usr/bin/env bash
#
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
#
# Network kill switch consensus safety rules (SPORK_KILLSWITCH_PLAN.md §7):
#  1. The kill switch is referenced only from reviewed files (allow-list), so a
#     check cannot reach block or transaction validity code through a new file.
#  2. In validation.cpp, IsKilled()/AnyKilledInGroup() appear only inside the
#     mempool helpers, and those helpers are called only from mempool code
#     (an exact call count, so a call from block code fails).
#  3. IsSporkActive() is never called with a kill-range spork.

export LC_ALL=C
cd "$(git rev-parse --show-toplevel)" || exit 1

EXIT_CODE=0

# Rule 1: allow-list. Adding a file here needs a review that it holds no block
# or transaction validity code path (see doc/killswitch.md, "Adding a bit").
ALLOWED_FILES=(
    src/init.cpp
    src/killswitch.cpp
    src/killswitch.h
    src/net_processing.cpp
    src/qt/bitcoingui.cpp
    src/qt/masternodelist.cpp
    src/qt/messagingpage.cpp
    src/qt/paymentserver.cpp
    src/qt/walletmodel.cpp
    src/rpc/misc.cpp
    src/rpc/server.cpp
    src/smsg/smessage.cpp
    src/spork.cpp
    src/spork.h
    src/validation.cpp
    src/wallet/wallet.cpp
    src/zmq/zmqpublishnotifier.cpp
)
USED=$(git grep --untracked -l -E 'IsKilled\(|AnyKilledInGroup\(|killswitch::|<killswitch\.h>' -- 'src/*' ':(exclude)src/test/*')
for f in ${USED}; do
    found=0
    for a in "${ALLOWED_FILES[@]}"; do
        [[ "${f}" == "${a}" ]] && found=1 && break
    done
    if [[ ${found} -eq 0 ]]; then
        echo "Kill switch referenced from a file not on the reviewed allow-list (test/lint/lint-killswitch.sh): ${f}"
        EXIT_CODE=1
    fi
done

# Rule 2a: in validation.cpp kill state is read only inside the mempool helpers.
OUTPUT=$(awk '
    /^static std::string KillSwitchMempool(Script)?Reject\(/ || /^size_t RemoveKilledFromMempool\(/ { inside = 1 }
    inside && /^}/ { inside = 0; next }
    (/IsKilled\(/ || /AnyKilledInGroup\(/) && !inside { print FILENAME ":" FNR ": " $0 }
' src/validation.cpp)
if [[ -n "${OUTPUT}" ]]; then
    echo "Kill state read in validation.cpp outside the mempool helpers (forbidden):"
    echo "${OUTPUT}"
    EXIT_CODE=1
fi

# Rule 2b: exact call sites of the helpers (definition + calls). KillSwitchMempoolReject:
# AcceptToMemoryPoolWorker and RemoveKilledFromMempool. KillSwitchMempoolScriptReject:
# AcceptToMemoryPoolWorker only.
check_count() {
    local name="$1" want="$2" got
    got=$(grep -c -E "${name}\(" src/validation.cpp)
    if [[ "${got}" != "${want}" ]]; then
        echo "${name}() appears ${got} times in src/validation.cpp, expected ${want} (definition and reviewed mempool callers only)"
        EXIT_CODE=1
    fi
}
check_count 'KillSwitchMempoolReject' 3
check_count 'KillSwitchMempoolScriptReject' 2
OUTPUT=$(git grep -n -E 'RemoveKilledFromMempool\(' -- 'src/*' ':(exclude)src/test/*' ':(exclude)src/validation.cpp' ':(exclude)src/validation.h' ':(exclude)src/init.cpp')
if [[ -n "${OUTPUT}" ]]; then
    echo "RemoveKilledFromMempool() called outside the init.cpp scheduler task:"
    echo "${OUTPUT}"
    EXIT_CODE=1
fi

# Rule 3: IsSporkActive with a kill spork (tests excluded: they check it returns false).
OUTPUT=$(git grep -n -E 'IsSporkActive\([^)]*SPORK_OMEGA_KILL' -- "src/*.cpp" "src/*.h" ":(exclude)src/test/*")
if [[ -n "${OUTPUT}" ]]; then
    echo "IsSporkActive() called with a kill switch spork (use killswitch::IsKilled):"
    echo "${OUTPUT}"
    EXIT_CODE=1
fi

exit ${EXIT_CODE}
