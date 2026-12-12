// Copyright (c) 2012-2014 The Bitcoin Core developers
// Copyright (c) 2014-2023 The Dash Core developers
// Copyright (c) 2026 The Omega Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_VERSION_H
#define BITCOIN_VERSION_H

/**
 * network protocol versioning
 */


//! 70234: SMSG network rules of 0.21.0 (19-bit free-message PoW, topic
//! messages stored and relayed by every node). SMSG is exchanged only with
//! peers at 70234 or later (MIN_SMSG_PROTO_VERSION); block and transaction
//! relay is unchanged.
//! 70235: stall-recovery fork at block 3,580,000 (difficulty relief after long
//! block gaps, 10 minute future block time limit). See FORK_3580000_MIN_PROTO_VERSION.
//! 70236: 0.21.0 spork key set (three new keys) and network kill switch. See
//! SPORK_KEYS_V2_PROTO_VERSION. No message format change.
static const int PROTOCOL_VERSION = 70236;

//! initial proto version, to be increased after version/verack negotiation
static const int INIT_PROTO_VERSION = 209;

//! disconnect from peers older than this proto version
static const int MIN_PEER_PROTO_VERSION = 70232;

//! minimum proto version of masternode to accept in DKGs. 70233 = the phantom-purge
//! fork protocol: DKGs only run once SPORK_17 is signed after the purge fork, by which
//! point every masternode must run the 0.20.9 binary anyway, so a lingering pre-fork
//! node is marked a bad member instead of stalling LLMQ_5_3 sessions.
static const int MIN_MASTERNODE_PROTO_VERSION = 70233;

//! nTime field added to CAddress, starting with this version;
//! if possible, avoid requesting addresses nodes older than this
static const int CADDR_TIME_VERSION = 31402;

//! protocol version is included in MNAUTH starting with this version
static const int MNAUTH_NODE_VER_VERSION = 70218;

//! introduction of QGETDATA/QDATA messages
static const int LLMQ_DATA_MESSAGES_VERSION = 70219;

//! introduction of instant send deterministic lock (ISDLOCK)
static const int ISDLOCK_PROTO_VERSION = 70220;

//! GOVSCRIPT was activated in this version
static const int GOVSCRIPT_PROTO_VERSION = 70221;

//! ADDRV2 was introduced in this version
static const int ADDRV2_PROTO_VERSION = 70223;

//! CCoinJoinStatusUpdate bug fix was introduced in this version
static const int COINJOIN_SU_PROTO_VERSION = 70224;

//! BLS scheme was introduced in this version
static const int BLS_SCHEME_PROTO_VERSION = 70225;

//! DSQ and DSTX started using protx hash in this version
static const int COINJOIN_PROTX_HASH_PROTO_VERSION = 70226;

//! Masternode type was introduced in this version
static const int DMN_TYPE_PROTO_VERSION = 70227;

//! Versioned Simplified Masternode List Entries were introduced in this version
static const int SMNLE_VERSIONED_PROTO_VERSION = 70228;

//! SMSG protocol version
static const int SMSG_PROTO_VERSION = 70229;

//! Minimum protocol version required once the block 3,200,000 fork enforcement height is reached
static const int FORK_3200000_MIN_PROTO_VERSION = 70232;

//! Minimum protocol version required once the phantom-masternode purge enforcement height is reached.
//! Bumped so pre-purge nodes (which still report 70232) are disconnected before the purge height,
//! avoiding a connected-but-conflicting chain split on merkleRootMNList. See nPhantomForkEnforcementHeight.
static const int FORK_3300000_MIN_PROTO_VERSION = 70233;

//! Minimum protocol version required once the stall-recovery fork enforcement height is reached.
//! 70234 already exists in builds without the fork rules, so fork-aware nodes report 70235.
//! See nPowEmergencyEnforcementHeight.
//! 70236 (not 70235): 70235 was never released, and development builds at 70235 lack the
//! governance pause and the 0.21.0 spork key set, so they are disconnected too.
static const int FORK_3580000_MIN_PROTO_VERSION = 70236;

//! First protocol version with the 0.21.0 spork key set. On mainnet sporks are relayed and
//! served only to peers at or above it: older peers know only the retired key and would
//! ban a node relaying a spork signed by a new key (spork.cpp ProcessSpork).
//! Unreleased 70235 builds also have the old key, hence a separate version.
static const int SPORK_KEYS_V2_PROTO_VERSION = 70236;

// Make sure that none of the values above collide with `ADDRV2_FORMAT`.

#endif // BITCOIN_VERSION_H
