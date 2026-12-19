// Copyright (c) 2020 The Stealth Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef _EXPLORECONSTANTS_H_
#define _EXPLORECONSTANTS_H_ 1

#include <string>
#include <map>

typedef std::pair<std::string, std::string> exploreKey_t;

// sorted in descending order
typedef std::map<int64_t, unsigned int,
                 std::greater<int64_t> > MapBalanceCounts;

//////////////////////////////////////////////////////////////////////////////
//
// explore index version
//
// The explore records are derived entirely from the chain, so when their
// layout or the rules that produce them change, the explore database
// (<datadir>/exploredb) is wiped and rebuilt on the next start (as if
// -reindexexplore were given). So is an explore database with no version.
//
// v2: coinstakes and qPoS claims that pay their owner's coins back are
//     recorded as a stake reward rather than as money flow (ADDR_TX_REWARD),
//     and the movement index was added
//     (MOVEMENT_QTY / MOVEMENT_SEQ).
//     Since v3.4.2.0 the records live in their own database, exploredb,
//     rather than in the txleveldb.
static const int EXPLORE_DB_VERSION = 2;


//////////////////////////////////////////////////////////////////////////////
//
// address transaction flags
//
// An in-out (ADDR_TX_INOUT, and each entry of an ADDR_LIST_VIO) packs the
// record ID together with the kind of record it refers to.
//
// Is Input (ADDR_TX_INPUT)
const int FLAG_ADDR_TX = 1 << 30;
// Is Stake Reward (ADDR_TX_REWARD)
const int FLAG_ADDR_REWARD = 1 << 29;
// Neither flag: Is Output (ADDR_TX_OUTPUT)
//
// The flags are used on per-address record IDs, which should
//    never even be close to (1<<29)-1 elements
const int MASK_ADDR_TX = ~(FLAG_ADDR_TX | FLAG_ADDR_REWARD);


//////////////////////////////////////////////////////////////////////////////
//
// leveldb record strings for the explore API
//

const std::string EXPLORE_KEY = "EXPK";

// Explore Sentinel lexigraphical first key for iterating
const std::string EXPLORE_SENTINEL_LABEL = "";
const exploreKey_t EXPLORE_SENTINEL(EXPLORE_KEY, EXPLORE_SENTINEL_LABEL);

// Addr Qty
const std::string ADDR_QTY_INPUT_LABEL = "AQI";
const exploreKey_t ADDR_QTY_INPUT(EXPLORE_KEY, ADDR_QTY_INPUT_LABEL);

const std::string ADDR_QTY_OUTPUT_LABEL = "AQO";
const exploreKey_t ADDR_QTY_OUTPUT(EXPLORE_KEY, ADDR_QTY_OUTPUT_LABEL);

const std::string ADDR_QTY_INOUT_LABEL = "AQIO";
const exploreKey_t ADDR_QTY_INOUT(EXPLORE_KEY, ADDR_QTY_INOUT_LABEL);

const std::string ADDR_QTY_UNSPENT_LABEL = "AQU";
const exploreKey_t ADDR_QTY_UNSPENT(EXPLORE_KEY, ADDR_QTY_UNSPENT_LABEL);

const std::string ADDR_QTY_VIO_LABEL = "AQV";
const exploreKey_t ADDR_QTY_VIO(EXPLORE_KEY, ADDR_QTY_VIO_LABEL);

const std::string ADDR_QTY_REWARD_LABEL = "AQR";
const exploreKey_t ADDR_QTY_REWARD(EXPLORE_KEY, ADDR_QTY_REWARD_LABEL);

// Addr Tx
const std::string ADDR_TX_INPUT_LABEL = "ATI";
const exploreKey_t ADDR_TX_INPUT(EXPLORE_KEY, ADDR_TX_INPUT_LABEL);

const std::string ADDR_TX_OUTPUT_LABEL = "ATO";
const exploreKey_t ADDR_TX_OUTPUT(EXPLORE_KEY, ADDR_TX_OUTPUT_LABEL);

const std::string ADDR_TX_INOUT_LABEL = "ATIO";
const exploreKey_t ADDR_TX_INOUT(EXPLORE_KEY, ADDR_TX_INOUT_LABEL);

// A stake reward: what a coinstake (proof of stake) or a qPoS registry claim
// actually paid its owner.
//
// Both spend the owner's coins and pay them straight back with the reward
// added (a claim, less its fee). Recorded as inputs and outputs, that is a
// large debit and a slightly larger credit, which reads as money flowing out
// and back in. When every input and every output belongs to one address only
// the net gain is income, so that is all the history (in-outs, VIOs) and the
// received total show (see ExploreGetStakeReward() in explore.cpp). The
// transaction's real inputs and outputs are still
// recorded as ADDR_TX_INPUT / ADDR_TX_OUTPUT, because they are UTXOs that
// later transactions spend.
//
// Stored as an ExploreOutput: txid, vout of the first output paying back,
// amount = the reward, balance = the address balance after the transaction.
const std::string ADDR_TX_REWARD_LABEL = "ATR";
const exploreKey_t ADDR_TX_REWARD(EXPLORE_KEY, ADDR_TX_REWARD_LABEL);

// Addr Lookup
const std::string ADDR_LOOKUP_OUTPUT_LABEL = "ALO";
const exploreKey_t ADDR_LOOKUP_OUTPUT(EXPLORE_KEY, ADDR_LOOKUP_OUTPUT_LABEL);

// Addr List
const std::string ADDR_LIST_VIO_LABEL = "ALV";
const exploreKey_t ADDR_LIST_VIO(EXPLORE_KEY, ADDR_LIST_VIO_LABEL);

const std::string ADDR_LIST_TXDESC_LABEL = "ALT";
const exploreKey_t ADDR_LIST_TXDESC(EXPLORE_KEY, ADDR_LIST_TXDESC_LABEL);

// Addr Value
const std::string ADDR_BALANCE_LABEL = "AB";
const exploreKey_t ADDR_BALANCE(EXPLORE_KEY, ADDR_BALANCE_LABEL);

const std::string ADDR_VALUEIN_LABEL = "AVI";
const exploreKey_t ADDR_VALUEIN(EXPLORE_KEY, ADDR_VALUEIN_LABEL);

const std::string ADDR_VALUEOUT_LABEL = "AVO";
const exploreKey_t ADDR_VALUEOUT(EXPLORE_KEY, ADDR_VALUEOUT_LABEL);

// Addr Set
const std::string ADDR_SET_BAL_LABEL = "ASB";
const exploreKey_t ADDR_SET_BAL(EXPLORE_KEY, ADDR_SET_BAL_LABEL);

// Movement index: chain-wide, value-filtered, self-sends excluded.
//
// A transaction is recorded when, summing by recipient, some address that
// none of its inputs came from receives at least MOVEMENT_FLOOR. A stake
// paying its principal back to the staker is therefore never a movement.
//
// The floor decides what gets recorded, so changing it requires a rebuild
// (bump EXPLORE_DB_VERSION). Callers may filter harder at query time, because
// each record carries the value that qualified it.
//
// The floor must sit above the block reward, or the newest pages fill up with
// freshly minted coin rather than transfers.
static const int64_t MOVEMENT_FLOOR = 1000;  // whole XST

const std::string MOVEMENT_QTY_LABEL = "MQ";
const exploreKey_t MOVEMENT_QTY(EXPLORE_KEY, MOVEMENT_QTY_LABEL);

const std::string MOVEMENT_SEQ_LABEL = "MS";
const exploreKey_t MOVEMENT_SEQ(EXPLORE_KEY, MOVEMENT_SEQ_LABEL);

// Explore index version (see EXPLORE_DB_VERSION)
const std::string EXPLORE_VERSION_LABEL = "EV";
const exploreKey_t EXPLORE_VERSION(EXPLORE_KEY, EXPLORE_VERSION_LABEL);

// Last block indexed: (hash, height)
const std::string EXPLORE_BEST_LABEL = "EB";
const exploreKey_t EXPLORE_BEST(EXPLORE_KEY, EXPLORE_BEST_LABEL);

// Tx Info
const std::string EXPLORE_TX_LABEL = "ETX";
const exploreKey_t EXPLORE_TX(EXPLORE_KEY, EXPLORE_TX_LABEL);


#endif  // _EXPLORECONSTANTS_H_
