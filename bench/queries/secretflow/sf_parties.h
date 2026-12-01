#pragma once

/**
 * @file sf_parties.h
 * @brief Which party owns which SecretFlow input table.
 *
 * 2PC (Beaver): P0 and P1 are the data owners.
 * ASTRA 3PC: P0 is the offline helper and owns no data; P1 and P2 are the data owners. Every
 * party still runs the same MPC call sequence so that the offline work lines up.
 */

#include "orq.h"

namespace sf_parties {

#ifdef MPC_PROTOCOL_ASTRA_3PC
inline constexpr int kFirstOwner = 1;   // "Alice"
inline constexpr int kSecondOwner = 2;  // "Bob"
inline constexpr bool kHasDataFreeParty = true;
#else
inline constexpr int kFirstOwner = 0;
inline constexpr int kSecondOwner = 1;
inline constexpr bool kHasDataFreeParty = false;
#endif

/**
 * @brief True if `pid` has plaintext input. Under ASTRA, P0 does not, so it skips the local SQLite
 * work (but still takes part in every MPC call and in the table-size exchange).
 */
inline bool holds_data(int pid) { return !(kHasDataFreeParty && pid == 0); }

/**
 * @brief True when run with `-D <seed>`: all parties then generate identical plaintext tables (see
 * tpch_dbgen.h), so any party's SQLite copy equals the data the owners secret-share. This enables
 * the SQLite correctness check even when the two tables have different owners.
 */
inline bool seeded_data() {
    static const bool seeded = orq::service::runTime->getArg<long>("data-seed", "D", -1) >= 0;
    return seeded;
}

/**
 * @brief Call on EVERY party, at the same point of the program, right before an exchange in which P0
 * receives raw data over comm0 (the table-size exchange). No-op for 2PC.
 *
 * Under ASTRA's phase split P0 deals ahead and hands its preprocessing to P1/P2 only when a window
 * ends. P1 and P2 cannot send P0 anything before they have loaded the window with the frames dealt so
 * far, while P0 waits for that data and so never ends the window: a deadlock. As before an open
 * (`before_open`), P0 therefore ends its window here; `begin_main_op` gives the step its own
 * operation id on all three parties, so the operation numbering stays identical.
 */
inline void before_raw_p0_receive() {
#ifdef MPC_PROTOCOL_ASTRA_3PC
    if (orq::service::protocol_hooks.before_open) {
        orq::service::protocol_hooks.before_open();
    }
    orq::astra::begin_main_op();
#endif
}

}  // namespace sf_parties
