// Copyright (c) 2026 The Stealth Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef _EXPLOREMOVEMENT_H_
#define _EXPLOREMOVEMENT_H_ 1

#include "uint256.h"
#include "serialize.h"

#include "json/json_spirit_utils.h"


// One entry in the chain-wide movement index: a transaction that actually
// moved a non-trivial amount between parties.
//
// A transaction is recorded when, summing by recipient, some address that
// none of its inputs came from receives at least MOVEMENT_FLOOR (see
// ExploreConstants.hpp and IsMovement() in explore.cpp).
//
// Excluding the senders is what makes the index worth having. On a
// proof-of-stake chain most large outputs are a stake returning its own
// principal to the address that staked it. They are not movement by any
// reading, and excluding them is what makes a useful floor cheap to store.
//
// nValue is the largest amount any one such address received, kept so that a
// caller can ask for a higher cutoff than the one the index was built with,
// without the index having to be rebuilt to answer.
class ExploreMovement
{
private:
    int nVersion;
public:
    static const int CURRENT_VERSION = 1;

    uint256 txid;
    int nHeight;
    int64_t nValue;

    void SetNull();

    ExploreMovement();

    ExploreMovement(const uint256& txidIn,
                    const int nHeightIn,
                    const int64_t nValueIn);

    void AsJSON(json_spirit::Object& objRet) const;

    IMPLEMENT_SERIALIZE
    (
        READWRITE(this->nVersion);
        nSerVersion = this->nVersion;
        READWRITE(txid);
        READWRITE(nHeight);
        READWRITE(nValue);
    )
};

#endif  /* _EXPLOREMOVEMENT_H_ */
