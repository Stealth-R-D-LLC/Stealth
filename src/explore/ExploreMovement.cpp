// Copyright (c) 2026 The Stealth Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "ExploreMovement.hpp"

using namespace json_spirit;
using namespace std;

extern Value ValueFromAmount(int64_t amount);

void ExploreMovement::SetNull()
{
    nVersion = ExploreMovement::CURRENT_VERSION;
    txid = 0;
    nHeight = -1;
    nValue = 0;
}

ExploreMovement::ExploreMovement()
{
    SetNull();
}

ExploreMovement::ExploreMovement(const uint256& txidIn,
                                 const int nHeightIn,
                                 const int64_t nValueIn)
{
    nVersion = ExploreMovement::CURRENT_VERSION;
    txid = txidIn;
    nHeight = nHeightIn;
    nValue = nValueIn;
}

void ExploreMovement::AsJSON(Object& objRet) const
{
    objRet.clear();
    objRet.push_back(Pair("txid", txid.GetHex()));
    objRet.push_back(Pair("height", nHeight));
    objRet.push_back(Pair("value", ValueFromAmount(nValue)));
}
