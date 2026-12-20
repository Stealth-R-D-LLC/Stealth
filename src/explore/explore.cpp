// Copyright (c) 2020 The Stealth Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "txdb-leveldb.h"
#include "exploredb-leveldb.h"
#include "base58.h"
#include "main.h"
#include "explore.hpp"
#include "ExploreMovement.hpp"

using namespace std;


//////////////////////////////////////////////////////////////////////////////
//
// global variables
//

bool fWithExploreAPI = false;
bool fDebugExplore = false;
bool fReindexExplore = false;

int64_t nMaxDust = chainParams.DEFAULT_MAXDUST;

// As an STL map, this is ordered decreasing (big balances first).
// These are ordered in-memory keys to sets of addresses,
// and are used to lookup addresses with these balances in the database.
// Values are the number of addresses for each balance. This allows to iterate
// over the balances to find, say, the top 100 addresses.
MapBalanceCounts mapAddressBalances;


//////////////////////////////////////////////////////////////////////////////
//
// functions
//

bool _Err(const char *pmsg,
          const string& strAddr,
          int nID,
          const uint256& txid,
          int n,
          const uint256& hashPrev=0,
          int nPrev=-1)
{
    string result(pmsg);
    result += strprintf("\n    %s (record ID=%d):\n  this: %s-%d",
                        strAddr.c_str(), nID,
                        txid.GetHex().c_str(), n);

    if ((hashPrev > 0) && (nPrev >= 0))
    {
        result += strprintf("\n  prev: %s-%d",
                            hashPrev.GetHex().c_str(), nPrev);
    }

    return error(result);
}


void ExploreGetDestinations(const vector<CTxOut>& vout, VecDest& vret)
{
    BOOST_FOREACH(const CTxOut& txout, vout)
    {
        vector<string> vAddrs;
        int nReq;
        const char* type;

        txnouttype t;
        vector<CTxDestination> vTxDest;
        if (ExtractDestinations(txout.scriptPubKey, t, vTxDest, nReq))

        {
            BOOST_FOREACH(const CTxDestination& txdest, vTxDest)
            {
                vAddrs.push_back(CBitcoinAddress(txdest).ToString());
            }
            type = GetTxnOutputType(t);
        }
        else
        {
            nReq = 0;
            if ((t >= TX_PURCHASE1) && (t <= TX_FEEWORK))
            {
                type = GetTxnOutputType(t);
            }
            else
            {
                type = GetTxnOutputType(TX_NONSTANDARD);
            }
        }

        ExploreDestination d(vAddrs, nReq, txout.nValue, type);
        vret.push_back(d);
    }
}


void UpdateMapAddressBalances(const MapBalanceCounts& mapAddressBalancesAdd,
                              const set<int64_t>& setAddressBalancesRemove,
                              MapBalanceCounts& mapAddressBalancesRet)
{
   /**********************************************************************
    * update the in-memory mapAddressBalances
    **********************************************************************/
    // sanity check: intersection set should be empty
    set<int64_t> setAddressBalancesAdd;
    BOOST_FOREACH(const MapBalanceCounts::value_type& p, mapAddressBalancesAdd)
    {
        setAddressBalancesAdd.insert(p.first);
    }
    set<int64_t> intersection;
    set_intersection(setAddressBalancesAdd.begin(),
                     setAddressBalancesAdd.end(),
                     setAddressBalancesRemove.begin(),
                     setAddressBalancesRemove.end(),
                     inserter(intersection, intersection.begin()));
    assert(intersection.empty());
    // remove
    BOOST_FOREACH(int64_t b, setAddressBalancesRemove)
    {
        mapAddressBalancesRet.erase(b);
    }
    // add
    BOOST_FOREACH(const MapBalanceCounts::value_type& p, mapAddressBalancesAdd)
    {
        mapAddressBalancesRet[p.first] = p.second;
    }
}

// The txid of the record an in-out refers to: an input, an output, or a
// stake reward. Used to tell whether a VIO list belongs to the current tx.
static bool ExploreReadInOutTxID(CTxDB& txdb,
                                 const string& strAddr,
                                 const ExploreInOutLookup& inout,
                                 uint256& txidRet)
{
    CExploreDB& exploredb = txdb.Explore();
    if (inout.IsInput())
    {
        ExploreInput in;
        if (!exploredb.ReadAddrTx(ADDR_TX_INPUT, strAddr, inout.GetID(), in))
        {
            return false;
        }
        txidRet = in.txid;
    }
    else
    {
        ExploreOutput out;
        const exploreKey_t& t = inout.IsReward() ? ADDR_TX_REWARD :
                                                   ADDR_TX_OUTPUT;
        if (!exploredb.ReadAddrTx(t, strAddr, inout.GetID(), out))
        {
            return false;
        }
        txidRet = out.txid;
    }
    return true;
}


// The address of a script, named the same way the connect and disconnect
// functions name it, for the script types they track. False for anything
// else (nonstandard, multisig, qPoS registry, null data, ...).
static bool ExploreAddressOf(const CScript& script, string& strAddrRet)
{
    txnouttype typetxo;
    vector<valtype> vSolutions;
    if (!Solver(script, typetxo, vSolutions))
    {
        return false;
    }
    switch (typetxo)
    {
    case TX_PUBKEY:
    case TX_PUBKEYHASH:
    case TX_CLAIM:
    case TX_SCRIPTHASH:
        break;
    default:
        return false;
    }
    CTxDestination dest;
    if (!ExtractDestination(script, dest))
    {
        return false;
    }
    strAddrRet = CBitcoinAddress(dest).ToString();
    return true;
}


// Does tx carry a qPoS registry claim (a TX_CLAIM output)?
static bool ExploreIsClaim(const CTransaction& tx)
{
    BOOST_FOREACH(const CTxOut& txout, tx.vout)
    {
        txnouttype typetxo;
        vector<valtype> vSolutions;
        if (Solver(txout.scriptPubKey, typetxo, vSolutions) &&
            (typetxo == TX_CLAIM))
        {
            return true;
        }
    }
    return false;
}


// Is tx a stake payout that pays one address its own coins back?
//
// Two kinds of transaction pay a staker this way:
//
//   * a coinstake (proof of stake, before qPoS) spends the staker's coins
//     and pays them back with the stake reward added -- the reward is part
//     of the coinstake, not the coinbase;
//   * a qPoS registry claim spends one of the claimant's coins and pays it
//     back with the claimed staking rewards added, less the fee. The wallet
//     always pays the claim to the claimant's own key.
//
// Recorded as ordinary inputs and outputs, either shows a large debit and a
// slightly larger credit, which explorers read as money flowing out and back
// in. When every input and every output belongs to the same address, none of
// that is money flow except the net gain, so the caller records the UTXOs
// and the balance as usual but replaces the history entries (in-outs, VIO,
// value in, value out) with a single stake reward of the net amount. For a
// claim that is the claimed amount less the fee: what the address gained.
//
// Anything else is recorded as it stands: a payout to some other address (or
// to any output this index does not track) is a real transfer, and one whose
// outputs come to less than its inputs earned nothing.
//
// The same answer must come out at disconnect as at connect, and it does:
// it depends only on the transaction and the outputs it spends.
//
// strAddrRet: the staker (or claimant)
// nVoutRet:   the first output paying the coins back
// nRewardRet: outputs minus inputs (0 is possible: a pure wash)
static bool ExploreGetStakeReward(const CTransaction& tx,
                                  const MapPrevTx& mapInputs,
                                  string& strAddrRet,
                                  int& nVoutRet,
                                  int64_t& nRewardRet)
{
    const bool fCoinStake = tx.IsCoinStake();
    if (!fCoinStake && (tx.IsCoinBase() || !ExploreIsClaim(tx)))
    {
        return false;
    }
    string strStaker;
    int64_t nValueIn = 0;
    BOOST_FOREACH(const CTxIn& txIn, tx.vin)
    {
        const CTxOut txOut = GetOutputFor(txIn, mapInputs);
        string strAddr;
        if (!ExploreAddressOf(txOut.scriptPubKey, strAddr))
        {
            return false;
        }
        if (strStaker.empty())
        {
            strStaker = strAddr;
        }
        else if (strAddr != strStaker)
        {
            return false;
        }
        nValueIn += txOut.nValue;
    }
    int64_t nValueOut = 0;
    int nVout = -1;
    // vout[0] of a coinstake is its marker
    for (unsigned int n = (fCoinStake ? 1 : 0); n < tx.vout.size(); ++n)
    {
        string strAddr;
        if (!ExploreAddressOf(tx.vout[n].scriptPubKey, strAddr) ||
            (strAddr != strStaker))
        {
            return false;
        }
        if (nVout < 0)
        {
            nVout = (int)n;
        }
        nValueOut += tx.vout[n].nValue;
    }
    if (strStaker.empty() || (nVout < 0) || (nValueOut < nValueIn))
    {
        return false;
    }
    strAddrRet = strStaker;
    nVoutRet = nVout;
    nRewardRet = nValueOut - nValueIn;
    return true;
}


// Does this transaction belong in the movement index?
//
// Summing by recipient, does some address that none of the inputs came from
// receive at least MOVEMENT_FLOOR?
//
// Excluding the senders is what makes the index worth having. On a
// proof-of-stake chain most large outputs are a stake handing its principal
// back to the address that staked it; they are not movement, and dropping
// them keeps the index small enough to make a useful floor affordable.
//
// Summing by recipient, not by output, because ExploreGetDestinations() emits
// one entry per vout and a transaction may pay the same address in several of
// them. What moved to a party is the total they received. Only what reaches
// an address the inputs did not come from counts: a large self-return beside
// a small payment elsewhere is a small movement, not a large one. Nothing
// looks at output sizes to guess which output is change.
//
// Returns the largest amount received by any one such address in nValueRet.
static bool IsMovement(const VecDest& vFrom, const VecDest& vTo,
                       int64_t& nValueRet)
{
    // every address the inputs came from
    set<string> setFrom;
    BOOST_FOREACH(const ExploreDestination& dest, vFrom)
    {
        BOOST_FOREACH(const string& strAddr, dest.addresses)
        {
            setFrom.insert(strAddr);
        }
    }

    map<string, int64_t> mapTo;
    BOOST_FOREACH(const ExploreDestination& dest, vTo)
    {
        BOOST_FOREACH(const string& strAddr, dest.addresses)
        {
            if (setFrom.count(strAddr) != 0)
            {
                continue;   // back to a sender: not movement
            }
            mapTo[strAddr] += dest.amount;
        }
    }

    int64_t nBest = 0;
    map<string, int64_t>::const_iterator it;
    for (it = mapTo.begin(); it != mapTo.end(); ++it)
    {
        if ((it->second >= (MOVEMENT_FLOOR * COIN)) && (it->second > nBest))
        {
            nBest = it->second;
        }
    }

    nValueRet = nBest;
    return (nBest > 0);
}


// Records a stake payout's reward (see ExploreGetStakeReward) as the address's
// history entry for the coinstake or claim: a reward record, an in-out to it,
// a VIO for the tx, and the reward added to the value in. The balance needs
// no change here: the payout's real inputs and outputs already moved it.
//
// Called after the payout's inputs and outputs are connected, so it is
// the last in-out for the address, and the first thing undone on disconnect.
static bool ExploreConnectReward(CTxDB& txdb,
                                 const int nHeight,
                                 const int nVtx,
                                 const uint256& txid,
                                 const string& strAddr,
                                 const int nVout,
                                 const int64_t nReward)
{
    CExploreDB& exploredb = txdb.Explore();
   /***************************************************************
    * 1. add the reward record
    ***************************************************************/
    int64_t nBalance;
    if (!exploredb.ReadAddrValue(ADDR_BALANCE, strAddr, nBalance))
    {
        return _Err("ExploreConnectReward() : can't read addr balance",
                    strAddr, -1, txid, nVout);
    }
    int nQtyRewards;
    if (!exploredb.ReadAddrQty(ADDR_QTY_REWARD, strAddr, nQtyRewards))
    {
        return _Err("ExploreConnectReward() : can't read qty rewards",
                    strAddr, nQtyRewards, txid, nVout);
    }
    if (nQtyRewards < 0)
    {
        // This should never happen: negative number of rewards
        return _Err("ExploreConnectReward() : TSNH negative rewards",
                    strAddr, nQtyRewards, txid, nVout);
    }
    nQtyRewards += 1;
    if (exploredb.AddrTxIsViable(ADDR_TX_REWARD, strAddr, nQtyRewards))
    {
        // This should never happen: reward record already exists
        return _Err("ExploreConnectReward() : TSNH reward exists",
                    strAddr, nQtyRewards, txid, nVout);
    }
    if (!exploredb.WriteAddrQty(ADDR_QTY_REWARD, strAddr, nQtyRewards))
    {
        return _Err("ExploreConnectReward() : can't write qty rewards",
                    strAddr, nQtyRewards, txid, nVout);
    }
    ExploreOutput reward;
    reward.Set(txid, nVout, nReward, nBalance);
    if (!exploredb.WriteAddrTx(ADDR_TX_REWARD, strAddr, nQtyRewards, reward))
    {
        return _Err("ExploreConnectReward() : can't write reward",
                    strAddr, nQtyRewards, txid, nVout);
    }

   /***************************************************************
    * 2. add the in-out
    ***************************************************************/
    int nQtyInOuts;
    if (!exploredb.ReadAddrQty(ADDR_QTY_INOUT, strAddr, nQtyInOuts))
    {
        return _Err("ExploreConnectReward() : can't read qty in-outs",
                    strAddr, nQtyInOuts, txid, nVout);
    }
    if (nQtyInOuts < 0)
    {
        // This should never happen: negative number of in-outs
        return _Err("ExploreConnectReward() : TSNH negative in-outs",
                    strAddr, nQtyInOuts, txid, nVout);
    }
    nQtyInOuts += 1;
    if (exploredb.AddrTxIsViable(ADDR_TX_INOUT, strAddr, nQtyInOuts))
    {
        // This should never happen: in-out already exists
        return _Err("ExploreConnectReward() : TSNH reward in-out exists",
                    strAddr, nQtyInOuts, txid, nVout);
    }
    if (!exploredb.WriteAddrQty(ADDR_QTY_INOUT, strAddr, nQtyInOuts))
    {
        return _Err("ExploreConnectReward() : can't write qty of in-outs",
                    strAddr, nQtyInOuts, txid, nVout);
    }
    ExploreInOutLookup newInOut = ExploreInOutLookup::Reward(nQtyRewards);
    if (!exploredb.WriteAddrTx(ADDR_TX_INOUT, strAddr, nQtyInOuts, newInOut))
    {
        return _Err("ExploreConnectReward() : can't write reward in-out",
                    strAddr, nQtyInOuts, txid, nVout);
    }
    if (fDebugExplore && !fReindexExplore)
    {
        printf("EXPLORE connecting REWARD in-out (%d)\n"
               "   %s - %d\n   %d:%s\n",
               nQtyInOuts,
               strAddr.c_str(), nQtyRewards,
               nVout, txid.GetHex().c_str());
    }

   /***************************************************************
    * 3. add the in-out to the iolist (vector of in-outs)
    ***************************************************************/
    int nQtyVIOStored;
    if (!exploredb.ReadAddrQty(ADDR_QTY_VIO, strAddr, nQtyVIOStored))
    {
        return _Err("ExploreConnectReward() : can't read qty vios",
                    strAddr, nQtyVIOStored, txid, nVout);
    }
    if (nQtyVIOStored < 0)
    {
        // This should never happen: negative number of txs
        return _Err("ExploreConnectReward() : TSNH negative txs",
                    strAddr, nQtyVIOStored, txid, nVout);
    }
    int nQtyVIO = nQtyVIOStored;
    ExploreInOutList iolist(nHeight, nVtx);
    if (nQtyVIOStored > 0)
    {
        if (!exploredb.ReadAddrList(ADDR_LIST_VIO, strAddr, nQtyVIOStored, iolist))
        {
            return _Err("ExploreConnectReward() : can't read in-out list",
                        strAddr, nQtyVIOStored, txid, nVout);
        }
    }
    // A stake payout records nothing else for its address, so the list in
    // hand should belong to an earlier tx, but check rather than assume.
    uint256 txidStored;  // inits to 0 (false)
    if (!iolist.vinouts.empty())
    {
        ExploreInOutLookup lastInOut(iolist.vinouts.front());
        if (!ExploreReadInOutTxID(txdb, strAddr, lastInOut, txidStored))
        {
            return _Err("ExploreConnectReward() : can't read listed in-out",
                        strAddr, lastInOut.GetID(), txid, nVout);
        }
    }
    if ((nQtyVIOStored == 0) || (txidStored != txid))
    {
        // new tx: new record means new vio
        nQtyVIO += 1;
        if (!exploredb.WriteAddrQty(ADDR_QTY_VIO, strAddr, nQtyVIO))
        {
            return _Err("ExploreConnectReward() : can't write qty of txs",
                        strAddr, nQtyVIO, txid, nVout);
        }
        iolist.Clear(nHeight, nVtx);
    }
    iolist.vinouts.push_back(newInOut.Get());
    if (!exploredb.WriteAddrList(ADDR_LIST_VIO, strAddr, nQtyVIO, iolist))
    {
        return _Err("ExploreConnectReward() : can't write vio",
                    strAddr, nQtyVIO, txid, nVout);
    }

   /***************************************************************
    * 4. update the value in (the reward is what was received)
    ***************************************************************/
    int64_t nValueIn;
    if (!exploredb.ReadAddrValue(ADDR_VALUEIN, strAddr, nValueIn))
    {
        return _Err("ExploreConnectReward() : can't read addr value in",
                    strAddr, -1, txid, nVout);
    }
    nValueIn += nReward;
    if (!exploredb.WriteAddrValue(ADDR_VALUEIN, strAddr, nValueIn))
    {
        return _Err("ExploreConnectReward() : can't write addr value in",
                    strAddr, -1, txid, nVout);
    }

    return true;
}


// Exact reverse of ExploreConnectReward.
static bool ExploreDisconnectReward(CTxDB& txdb,
                                    const uint256& txid,
                                    const string& strAddr,
                                    const int nVout,
                                    const int64_t nReward)
{
    CExploreDB& exploredb = txdb.Explore();
   /***************************************************************
    * 1. remove the reward record
    ***************************************************************/
    int nQtyRewards;
    if (!exploredb.ReadAddrQty(ADDR_QTY_REWARD, strAddr, nQtyRewards))
    {
        return _Err("ExploreDisconnectReward() : can't read qty rewards",
                    strAddr, nQtyRewards, txid, nVout);
    }
    if (nQtyRewards < 1)
    {
        // This should never happen: no reward to remove
        return _Err("ExploreDisconnectReward() : TSNH no rewards",
                    strAddr, nQtyRewards, txid, nVout);
    }
    ExploreOutput storedReward;
    if (!exploredb.ReadAddrTx(ADDR_TX_REWARD, strAddr, nQtyRewards, storedReward))
    {
        return _Err("ExploreDisconnectReward() : can't read reward",
                    strAddr, nQtyRewards, txid, nVout);
    }
    if ((storedReward.txid != txid) ||
        (storedReward.vout != nVout) ||
        (storedReward.amount != nReward))
    {
        // This should never happen: stored reward doesn't match the tx
        return _Err("ExploreDisconnectReward() : TSNH stored reward doesn't match",
                    strAddr, nQtyRewards, txid, nVout);
    }
    if (!exploredb.RemoveAddrTx(ADDR_TX_REWARD, strAddr, nQtyRewards))
    {
        return _Err("ExploreDisconnectReward() : can't remove reward",
                    strAddr, nQtyRewards, txid, nVout);
    }
    if (!exploredb.WriteAddrQty(ADDR_QTY_REWARD, strAddr, nQtyRewards - 1))
    {
        return _Err("ExploreDisconnectReward() : can't write qty rewards",
                    strAddr, nQtyRewards - 1, txid, nVout);
    }

   /***************************************************************
    * 2. remove the in-out
    ***************************************************************/
    int nQtyInOuts;
    if (!exploredb.ReadAddrQty(ADDR_QTY_INOUT, strAddr, nQtyInOuts))
    {
        return _Err("ExploreDisconnectReward() : can't read qty in-outs",
                    strAddr, nQtyInOuts, txid, nVout);
    }
    if (nQtyInOuts < 1)
    {
        // This should never happen: no in-outs
        return _Err("ExploreDisconnectReward() : TSNH no in-outs",
                    strAddr, nQtyInOuts, txid, nVout);
    }
    ExploreInOutLookup storedInOut;
    if (!exploredb.ReadAddrTx(ADDR_TX_INOUT, strAddr, nQtyInOuts, storedInOut))
    {
        return _Err("ExploreDisconnectReward() : can't read in-out",
                    strAddr, nQtyInOuts, txid, nVout);
    }
    if (!storedInOut.IsReward() || (storedInOut.GetID() != nQtyRewards))
    {
        // This should never happen: last in-out is not this reward
        return _Err("ExploreDisconnectReward() : TSNH stored in-out doesn't match",
                    strAddr, nQtyInOuts, txid, nVout);
    }
    if (!exploredb.RemoveAddrTx(ADDR_TX_INOUT, strAddr, nQtyInOuts))
    {
        return _Err("ExploreDisconnectReward() : can't remove in-out",
                    strAddr, nQtyInOuts, txid, nVout);
    }
    if (!exploredb.WriteAddrQty(ADDR_QTY_INOUT, strAddr, nQtyInOuts - 1))
    {
        return _Err("ExploreDisconnectReward() : can't write qty in-outs",
                    strAddr, nQtyInOuts - 1, txid, nVout);
    }
    if (fDebugExplore && !fReindexExplore)
    {
        printf("EXPLORE disconnecting REWARD in-out (%d)\n"
               "   %s - %d\n   %d:%s\n",
               nQtyInOuts - 1,
               strAddr.c_str(), nQtyRewards,
               nVout, txid.GetHex().c_str());
    }

   /***************************************************************
    * 3. remove the in-out from the iolist (vector of in-outs)
    ***************************************************************/
    int nQtyVIO;
    if (!exploredb.ReadAddrQty(ADDR_QTY_VIO, strAddr, nQtyVIO))
    {
        return _Err("ExploreDisconnectReward() : can't read qty vios",
                    strAddr, nQtyVIO, txid, nVout);
    }
    if (nQtyVIO < 1)
    {
        // This should never happen: no txs
        return _Err("ExploreDisconnectReward() : TSNH no txs",
                    strAddr, nQtyVIO, txid, nVout);
    }
    ExploreInOutList iolist;
    if (!exploredb.ReadAddrList(ADDR_LIST_VIO, strAddr, nQtyVIO, iolist))
    {
        return _Err("ExploreDisconnectReward() : can't read vio",
                    strAddr, nQtyVIO, txid, nVout);
    }
    if (iolist.vinouts.empty() || (storedInOut.Get() != iolist.vinouts.back()))
    {
        // This should never happen: vio is inconsistent
        return _Err("ExploreDisconnectReward() : TSNH vio inconsistent",
                    strAddr, nQtyVIO, txid, nVout);
    }
    iolist.vinouts.pop_back();
    if (iolist.vinouts.empty())
    {
        if (!exploredb.RemoveAddrList(ADDR_LIST_VIO, strAddr, nQtyVIO))
        {
            return _Err("ExploreDisconnectReward() : TSNH can't remove vio",
                        strAddr, nQtyVIO, txid, nVout);
        }
        if (!exploredb.WriteAddrQty(ADDR_QTY_VIO, strAddr, nQtyVIO - 1))
        {
            return _Err("ExploreDisconnectReward() : TSNH can't write qty vios",
                        strAddr, nQtyVIO - 1, txid, nVout);
        }
    }
    else if (!exploredb.WriteAddrList(ADDR_LIST_VIO, strAddr, nQtyVIO, iolist))
    {
        return _Err("ExploreDisconnectReward() : TSNH can't write vio",
                    strAddr, nQtyVIO, txid, nVout);
    }

   /***************************************************************
    * 4. update the value in
    ***************************************************************/
    int64_t nValueIn;
    if (!exploredb.ReadAddrValue(ADDR_VALUEIN, strAddr, nValueIn))
    {
        return _Err("ExploreDisconnectReward() : can't read addr value in",
                    strAddr, -1, txid, nVout);
    }
    if (nReward > nValueIn)
    {
        // This should never happen: reward exceeds value in
        return _Err("ExploreDisconnectReward() : TSNH reward exceeds value in",
                    strAddr, -1, txid, nVout);
    }
    if (!exploredb.WriteAddrValue(ADDR_VALUEIN, strAddr, nValueIn - nReward))
    {
        return _Err("ExploreDisconnectReward() : can't write addr value in",
                    strAddr, -1, txid, nVout);
    }

    return true;
}


bool ExploreConnectInput(CTxDB& txdb,
                         const int nHeight,
                         const int nVtx,
                         const CTransaction& tx,
                         const unsigned int n,
                         const MapPrevTx& mapInputs,
                         const uint256& txid,
                         vector<CTxOut>& vPrevOutRet,
                         MapBalanceCounts& mapAddressBalancesAddRet,
                         set<int64_t>& setAddressBalancesRemoveRet,
                         const bool fMoneyFlow)
{
    CExploreDB& exploredb = txdb.Explore();
    const CTxIn& txIn = tx.vin[n];
    const CTxOut txOut = GetOutputFor(txIn, mapInputs);
    const int64_t nValue = txOut.nValue;
    const CScript &script = txOut.scriptPubKey;
    txnouttype typetxo;
    vector<valtype> vSolutions;
    if (!Solver(script, typetxo, vSolutions))
    {
        // this should never happen: input has insoluble script
        return error("ExploreConnectInput() : TSNH input %u has insoluble script: %s\n", n,
                     txid.ToString().c_str());
    }
    vPrevOutRet.push_back(txOut);
    switch (typetxo)
    {
    // standard destinations
    case TX_PUBKEY:
    case TX_PUBKEYHASH:
    case TX_CLAIM:
    case TX_SCRIPTHASH:
    {
        CTxDestination dest;
        if (!ExtractDestination(script, dest))
        {
            // This should never happen: scriptPubKey is bad?
            return error("ExploreConnectInput() : TSNH scriptPubKey is bad");
        }

        string strAddr = CBitcoinAddress(dest).ToString();

       /***************************************************************
        * 1. mark the previous output as spent (set the spent flag)
        ***************************************************************/
        // lookup the OutputID for the previous output
        int nOutputID = -1;
        if (!exploredb.ReadAddrLookup(ADDR_LOOKUP_OUTPUT,
                                 strAddr, txIn.prevout.hash, txIn.prevout.n,
                                 nOutputID))
        {
            return _Err("ExploreConnectInput(): can't read prev output ID",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }

        if (nOutputID < 1)
        {
            // This should never happen : invalid output ID
            return _Err("ExploreConnectInput(): TSNH invalid output ID",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // for sanity: check that the explore db and chain are synced
        ExploreOutput storedOut;
        if (!exploredb.ReadAddrTx(ADDR_TX_OUTPUT, strAddr, nOutputID, storedOut))
        {
            return _Err("ExploreConnectInput(): can't read prev output",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }

        if (storedOut.txid != txIn.prevout.hash)
        {
            // This should never happen, stored tx doesn't match
            return _Err("ExploreConnectInput() : TSNH stored prev tx doesn't match",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (storedOut.vout != (int)txIn.prevout.n)
        {
            // This should never happen, stored n doesn't match output n
            return _Err("ExploreConnectInput(): TSNH stored prev vout doesn't match",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (storedOut.IsSpent())
        {
            // This should never happen, stored output is spent
            return _Err("ExploreConnectInput(): TSNH stored prev output is spent",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }

        // write the previous output back, marked as spent
        storedOut.Spend(txid, n);
        if (!exploredb.WriteAddrTx(ADDR_TX_OUTPUT,
                              strAddr, nOutputID, storedOut))
        {
            return _Err("ExploreConnectInput(): can't write prev output",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }

       /***************************************************************
        * 2. update the balance
        ***************************************************************/
        int64_t nBalanceOld;
        if (!exploredb.ReadAddrValue(ADDR_BALANCE, strAddr, nBalanceOld))
        {
            return _Err("ExploreConnectInput() : can't read addr balance",
                        strAddr, -1, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (nValue > nBalanceOld)
        {
            // This should never happen: output value exceeds balance
            return _Err("ExploreConnectInput() : TSNH prev output value exceeds balance",
                        strAddr, -1, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        int64_t nBalanceNew = nBalanceOld - nValue;
        // no desire to remove evidence of this address here, even if no balance
        if (!exploredb.WriteAddrValue(ADDR_BALANCE, strAddr, nBalanceNew))
        {
            return _Err("ExploreConnectInput() : can't write addr balance",
                        strAddr, -1, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }

       /***************************************************************
        * 3. add the input
        ***************************************************************/
        int nQtyInputs;
        if (!exploredb.ReadAddrQty(ADDR_QTY_INPUT, strAddr, nQtyInputs))
        {
            return _Err("ExploreConnectInput() : can't read qty inputs",
                        strAddr, nQtyInputs, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (nQtyInputs < 0)
        {
            // This should never happen: negative number of inputs
            return _Err("ExploreConnectInput() : TSNH negative inputs",
                        strAddr, nQtyInputs, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        nQtyInputs += 1;
        if (exploredb.AddrTxIsViable(ADDR_TX_INPUT, strAddr, nQtyInputs))
        {
            // This should never happen, input tx already exists
            return _Err("ExploreConnectInput() : TSNH input tx exists",
                        strAddr, nQtyInputs, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // write the new index record
        if (!exploredb.WriteAddrQty(ADDR_QTY_INPUT, strAddr, nQtyInputs))
        {
            return _Err("ExploreConnectInput() : can't write qty of inputs",
                        strAddr, nQtyInputs, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // write the input record
        ExploreInput newIn;
        newIn.Set(txid, n,
                  txIn.prevout.hash, txIn.prevout.n,
                  nValue, nBalanceNew);
        if (!exploredb.WriteAddrTx(ADDR_TX_INPUT, strAddr, nQtyInputs, newIn))
        {
            return _Err("ExploreConnectInput() : can't write input",
                        strAddr, nQtyInputs, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }

      // ---- money flow: skipped for a stake payout (see ExploreGetStakeReward) ----
      if (fMoneyFlow)
      {
       /***************************************************************
        * 4. add the in-out
        ***************************************************************/
        int nQtyInOuts;
        if (!exploredb.ReadAddrQty(ADDR_QTY_INOUT, strAddr, nQtyInOuts))
        {
            return _Err("ExploreConnectInput() : can't read qty in-outs",
                        strAddr, nQtyInOuts, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (nQtyInOuts < 0)
        {
            // This should never happen: negative number of in-outs
            return _Err("ExploreConnectInput() : TSNH negative in-outs",
                        strAddr, nQtyInOuts, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        nQtyInOuts += 1;
        if (exploredb.AddrTxIsViable(ADDR_TX_INOUT, strAddr, nQtyInOuts))
        {
            // This should never happen, input in-out tx already exists
            return _Err("ExploreConnectInput() : TSNH input in-out tx exists",
                        strAddr, nQtyInOuts, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // write the new index record
        if (!exploredb.WriteAddrQty(ADDR_QTY_INOUT, strAddr, nQtyInOuts))
        {
            return _Err("ExploreConnectInput() : can't write qty of in-outs",
                        strAddr, nQtyInOuts, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // write the in-out record
        ExploreInOutLookup newInOut(nQtyInputs, true);
        if (!exploredb.WriteAddrTx(ADDR_TX_INOUT, strAddr, nQtyInOuts, newInOut))
        {
            return _Err("ExploreConnectInput() : can't write input in-out",
                        strAddr, nQtyInOuts, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (fDebugExplore && !fReindexExplore)
        {
            printf("EXPLORE connecting INPUT in-out (%d)\n"
                   "   %s - %d\n   %d:%s\n",
                   nQtyInOuts,
                   strAddr.c_str(), nQtyInputs,
                   n, txid.GetHex().c_str());
        }

       /***************************************************************
        * 5. add the in-out to the iolist (list of in-outs)
        ***************************************************************/
        // read the index (qty vios)
        int nQtyVIOStored;
        if (!exploredb.ReadAddrQty(ADDR_QTY_VIO, strAddr, nQtyVIOStored))
        {
            return _Err("ExploreConnectInput() : can't read qty vios",
                        strAddr, nQtyVIOStored, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        int nQtyVIO = nQtyVIOStored;
        // read the vio if necessary (necessary when not first tx for address)
        ExploreInOutList iolist(nHeight, nVtx);
        if (nQtyVIOStored == 0)
        {
            // first tx for this address
            nQtyVIO += 1;
        }
        else if (nQtyVIOStored > 0)
        {
            // not the first tx for address, read the vio
            if (!exploredb.ReadAddrList(ADDR_LIST_VIO, strAddr, nQtyVIOStored, iolist))
            {
                return _Err("ExploreConnectInput() : can't read in-out list",
                            strAddr, nQtyVIOStored, txid, n,
                            txIn.prevout.hash, txIn.prevout.n);
            }
        }
        else
        {
            // This should never happen: negative number of in-outs
            return _Err("ExploreConnectInput() : TSNH negative txs",
                        strAddr, nQtyVIOStored, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if ((nQtyVIOStored == 0) && !iolist.vinouts.empty())
        {
            // This should never happen: vio is already populated
            return _Err("ExploreConnectInput() : TSNH populated vio",
                        strAddr, nQtyVIOStored, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // nNewData harbors flag to distinguish input or output
        int nNewData = newInOut.Get();
        if (nNewData < 0)
        {
                return _Err(strprintf("ExploreConnectInput() : "
                                      "TSNH inout data negative (%d)",
                                      nNewData).c_str(),
                             strAddr, newInOut.GetID(), txid, n,
                             txIn.prevout.hash, txIn.prevout.n);
        }
        // The following loop
        //    1. determines whether the list for this address-tx pair exists
        //    2. ensures that the stored list has no duplicates
        //    3. ensures that the stored list is all for the same tx
        //    4. should all be in-memory and fast
        uint256 txidStored;  // inits to 0 (false)
        ExploreInOutList::storedlist_t::const_iterator ioit;
        for (ioit = iolist.vinouts.begin(); ioit != iolist.vinouts.end(); ++ioit)
        {
            // nOtherData harbors flag to distinguish input or output
            int nOtherData = (int)*ioit;
            // sanity check: no duplicates
            if (nOtherData == nNewData)
            {
                // this should never happen: input is already in list
                return _Err("ExploreConnectInput() : TSNH input already listed",
                            strAddr, newInOut.GetID(), txid, n,
                            txIn.prevout.hash, txIn.prevout.n);
            }
            // It is slightly more expensive to read all the in-outs
            // but we want to do a sanity check. Also, this should be fast.
            uint256 txidOther;
            ExploreInOutLookup otherInOut(nOtherData);
            if (!ExploreReadInOutTxID(txdb, strAddr, otherInOut, txidOther))
            {
                return _Err("ExploreConnectInput() : can't read listed in-out",
                            strAddr, otherInOut.GetID(), txid, n,
                            txIn.prevout.hash, txIn.prevout.n);
            }
            if (!txidStored)
            {
                txidStored = txidOther;
                // new tx
                if (txidStored != txid)
                {
                    nQtyVIO += 1;
                }
                if (!fDebugExplore)
                {
                    break;
                }
            }
            // sanity check: ensure all in-outs are from the same tx
            else if (txidOther != txidStored)
            {
                return _Err("ExploreConnectInput() : in-out from different tx",
                            strAddr, otherInOut.GetID(), txidStored, n,
                            txIn.prevout.hash, txIn.prevout.n);
            }
        }
        // new tx: write the new index record
        if (nQtyVIO == (nQtyVIOStored + 1))
        {
            if (!exploredb.WriteAddrQty(ADDR_QTY_VIO, strAddr, nQtyVIO))
            {
                return _Err("ExploreConnectInput() : can't write qty of txs",
                            strAddr, nQtyVIO, txid, n,
                            txIn.prevout.hash, txIn.prevout.n);
            }
            // new tx means new record means new vio
            iolist.Clear(nHeight, nVtx);
        }
        // sanity check: ensure counter was not incremented more than once
        else if (nQtyVIO > (nQtyVIOStored + 1))
        {
            // This should never happen: nQtyVIO incremented more than once
            return _Err("ExploreConnectInput() : TSNH qty vios overincrement",
                        strAddr, nQtyVIO, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // update or make a new record depending on qty vios
        iolist.vinouts.push_back(nNewData);
        if (!exploredb.WriteAddrList(ADDR_LIST_VIO, strAddr, nQtyVIO, iolist))
        {
            return _Err("ExploreConnectInput() : can't write vio",
                        strAddr, nQtyVIO, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }

       /***************************************************************
        * 6. update the value out (new input increases value out)
        ***************************************************************/
        int64_t nValueOut;
        if (!exploredb.ReadAddrValue(ADDR_VALUEOUT, strAddr, nValueOut))
        {
            return _Err("ExploreConnectInput() : can't read addr value out",
                        strAddr, -1, txid, n);
        }
        nValueOut += nValue;
        if (!exploredb.WriteAddrValue(ADDR_VALUEOUT, strAddr, nValueOut))
        {
            return _Err("ExploreConnectInput() : can't write addr value out",
                        strAddr, -1, txid, n);
        }


      }  // ---- end money flow ----

       /***************************************************************
        * 7. update the balance sets (for rich list, etc)
        ***************************************************************/
        set<string> setAddr;
        // no tracking of dust balances here
        if (nBalanceOld > nMaxDust)
        {
            if (!exploredb.ReadAddrSet(ADDR_SET_BAL, nBalanceOld, setAddr))
            {
                // This should never happen: no old balance
                return error("ExploreConnectInput() : TSNH no balance set for %s",
                             strAddr.c_str());
            }
            // remove from its old set
            setAddr.erase(strAddr);
            if (setAddr.empty())
            {
                if (!exploredb.RemoveAddrSet(ADDR_SET_BAL, nBalanceOld))
                {
                    return error("ExploreConnectInput() : can't remove addr set");
                }
                mapAddressBalancesAddRet.erase(nBalanceOld);
                setAddressBalancesRemoveRet.insert(nBalanceOld);
            }
            else
            {
                if (!exploredb.WriteAddrSet(ADDR_SET_BAL, nBalanceOld, setAddr))
                {
                    return error("ExploreConnectInput() : can't write addr set");
                }
                mapAddressBalancesAddRet[nBalanceOld] = setAddr.size();
                setAddressBalancesRemoveRet.erase(nBalanceOld);
            }
            // add to new set if non-dust
            //    (dust balances are not tracked this way)
            if (nBalanceNew > nMaxDust)
            {
                if (!exploredb.ReadAddrSet(ADDR_SET_BAL, nBalanceNew, setAddr))
                {
                    return error("ExploreConnectInput() : can't read addr set %s",
                                 FormatMoney(nBalanceNew).c_str());
                }
                if (setAddr.insert(strAddr).second == false)
                {
                    // This should never happen: address unexpectedly in set
                    return error("ExploreConnectInput() : TSNH address unexpectedly in set: %s",
                                 strAddr.c_str());
                }
                if (!exploredb.WriteAddrSet(ADDR_SET_BAL, nBalanceNew, setAddr))
                {
                    return error("ExploreConnectInput() : can't write addr set");
                }
                mapAddressBalancesAddRet[nBalanceNew] = setAddr.size();
                setAddressBalancesRemoveRet.erase(nBalanceNew);
            }
        }
    }
        break;
    // nonstandard
    case TX_NONSTANDARD:
    // musltisig
    case TX_MULTISIG:
    // qPoS (standard)
    case TX_PURCHASE1:
    case TX_PURCHASE4:
    case TX_SETOWNER:
    case TX_SETMANAGER:
    case TX_SETDELEGATE:
    case TX_SETCONTROLLER:
    case TX_ENABLE:
    case TX_DISABLE:
    case TX_SETMETA:
    // null data
    case TX_NULL_DATA:
    default:
        break;
    }  // switch
    return true;
}

bool ExploreConnectOutput(CTxDB& txdb,
                          const int nHeight,
                          const int nVtx,
                          const CTransaction& tx,
                          const unsigned int n,
                          const uint256& txid,
                          MapBalanceCounts& mapAddressBalancesAddRet,
                          set<int64_t>& setAddressBalancesRemoveRet,
                          const bool fMoneyFlow)
{
    CExploreDB& exploredb = txdb.Explore();
    if (tx.IsCoinStake() && (n == 0))
    {
        // skip coin stake marker output
        return true;
    }
    const CTxOut& txOut = tx.vout[n];
    const int64_t nValue = txOut.nValue;
    const CScript &script = txOut.scriptPubKey;
    txnouttype typetxo;
    vector<valtype> vSolutions;
    if (!Solver(script, typetxo, vSolutions))
    {
        // output has insoluble script -- skip
        // printf("ExploreConnectOutput() : output %u has insoluble script: %s\n", n,
        //        tx.GetHash().ToString().c_str());
        return true;
    }
    switch (typetxo)
    {
    // standard destinations
    case TX_PUBKEY:
    case TX_PUBKEYHASH:
    case TX_CLAIM:
    case TX_SCRIPTHASH:
    {
        CTxDestination dest;
        if (!ExtractDestination(script, dest))
        {
            // This should never happen: scriptPubKey is bad?
            return error("ExploreConnectOutput() : TSNH scriptPubKey is bad");
        }

        string strAddr = CBitcoinAddress(dest).ToString();

       /***************************************************************
        * 1. update the balance
        ***************************************************************/
        int64_t nBalanceOld;
        if (!exploredb.ReadAddrValue(ADDR_BALANCE, strAddr, nBalanceOld))
        {
            return _Err("ExploreConnectOutput() : can't read addr balance",
                        strAddr, -1, txid, n);
        }
        int64_t nBalanceNew = nBalanceOld + nValue;
        if (!exploredb.WriteAddrValue(ADDR_BALANCE, strAddr, nBalanceNew))
        {
            return _Err("ExploreConnectOutput() : can't write addr balance",
                        strAddr, -1, txid, n);
        }


       /***************************************************************
        * 2. add the output
        ***************************************************************/
        int nQtyOutputs;
        if (!exploredb.ReadAddrQty(ADDR_QTY_OUTPUT, strAddr, nQtyOutputs))
        {
            return _Err("ExploreConnectOutput() : can't read qty outputs",
                        strAddr, nQtyOutputs, txid, n);
        }
        if (nQtyOutputs < 0)
        {
            // This should never happen: negative number of outputs
            return _Err("ExploreConnectOutput() : TSNH negative outputs",
                        strAddr, nQtyOutputs, txid, n);
        }
        nQtyOutputs += 1;
        if (exploredb.AddrTxIsViable(ADDR_TX_OUTPUT, strAddr, nQtyOutputs))
        {
            // This should never happen, output tx already exists
            return _Err("ExploreConnectOutput() : TSNH output tx exists",
                        strAddr, nQtyOutputs, txid, n);
        }
        // write the new index record
        if (!exploredb.WriteAddrQty(ADDR_QTY_OUTPUT, strAddr, nQtyOutputs))
        {
            return _Err("ExploreConnectOutput() : can't write qty of outputs",
                        strAddr, nQtyOutputs, txid, n);
        }
        // write the output record
        ExploreOutput newOut;
        newOut.Set(txid, n, txOut.nValue, nBalanceNew);
        if (!exploredb.WriteAddrTx(ADDR_TX_OUTPUT, strAddr, nQtyOutputs, newOut))
        {
            return _Err("ExploreConnectOutput() : can't write output",
                        strAddr, nQtyOutputs, txid, n);
        }

       /***************************************************************
        * 3. add the output lookup
        ***************************************************************/
        // ensure the output lookup does not exist
        if (exploredb.AddrLookupIsViable(ADDR_LOOKUP_OUTPUT, strAddr, txid, n))
        {
            // This should never happen, output lookup already exists
            return _Err("ExploreConnectOutput() : TSNH lookup exists",
                        strAddr, nQtyOutputs, txid, n);
        }
        // fetch the OutputID
        if (!exploredb.WriteAddrLookup(ADDR_LOOKUP_OUTPUT, strAddr, txid, n,
                                                     nQtyOutputs))
        {
            return _Err("ExploreConnectOutput() : can't write lookup",
                        strAddr, nQtyOutputs, txid, n);
        }

      // ---- money flow: skipped for a stake payout (see ExploreGetStakeReward) ----
      if (fMoneyFlow)
      {
       /***************************************************************
        * 4. add the in-out
        ***************************************************************/
        int nQtyInOuts;
        if (!exploredb.ReadAddrQty(ADDR_QTY_INOUT, strAddr, nQtyInOuts))
        {
            return _Err("ExploreConnectOutput() : can't read qty in-outs",
                        strAddr, nQtyInOuts, txid, n);
        }
        if (nQtyInOuts < 0)
        {
            // This should never happen: negative number of in-outs
            return _Err("ExploreConnectOutput() : TSNH negative in-outs",
                        strAddr, nQtyInOuts, txid, n);
        }
        nQtyInOuts += 1;
        if (exploredb.AddrTxIsViable(ADDR_TX_INOUT, strAddr, nQtyInOuts))
        {
            // This should never happen, output in-out tx already exists
            return _Err("ExploreConnectOutput() : TSNH output in-out tx exists",
                        strAddr, nQtyInOuts, txid, n);
        }
        // write the new index record
        if (!exploredb.WriteAddrQty(ADDR_QTY_INOUT, strAddr, nQtyInOuts))
        {
            return _Err("ExploreConnectOutput() : can't write qty of in-outs",
                        strAddr, nQtyInOuts, txid, n);
        }
        // write the in-out record
        ExploreInOutLookup newInOut(nQtyOutputs, false);
        if (!exploredb.WriteAddrTx(ADDR_TX_INOUT, strAddr, nQtyInOuts, newInOut))
        {
            return _Err("ExploreConnectOutput() : can't write output in-out",
                        strAddr, nQtyInOuts, txid, n);
        }
        if (fDebugExplore && !fReindexExplore)
        {
            printf("EXPLORE connecting OUTPUT in-out (%d)\n"
                   "   %s - %d\n   %d:%s\n",
                   nQtyInOuts,
                   strAddr.c_str(), nQtyOutputs,
                   n, txid.GetHex().c_str());
        }

       /***************************************************************
        * 5. add the in-out to the iolist (vector of in-outs)
        ***************************************************************/
        // read the index (qty vios)
        int nQtyVIOStored;
        if (!exploredb.ReadAddrQty(ADDR_QTY_VIO, strAddr, nQtyVIOStored))
        {
            return _Err("ExploreConnectOutput() : can't read qty vios",
                        strAddr, nQtyVIOStored, txid, n);
        }
        int nQtyVIO = nQtyVIOStored;
        // read the vio if necessary (not the first tx for address)
        ExploreInOutList iolist(nHeight, nVtx);
        if (nQtyVIOStored == 0)
        {
            // first tx for this address
            nQtyVIO += 1;
        }
        else if (nQtyVIOStored > 0)
        {
            // not the first tx for address, read the vio
            if (!exploredb.ReadAddrList(ADDR_LIST_VIO, strAddr, nQtyVIOStored, iolist))
            {
                return _Err("ExploreConnectOutput() : can't read in-out list",
                            strAddr, nQtyVIOStored, txid, n);
            }
        }
        else
        {
            // This should never happen: negative number of in-outs
            return _Err("ExploreConnectOutput() : TSNH negative txs",
                        strAddr, nQtyVIOStored, txid, n);
        }
        if ((nQtyVIOStored == 0) & !iolist.vinouts.empty())
        {
            // This should never happen: negative number of in-outs
            return _Err("ExploreConnectOutput() : TSNH populated vio",
                        strAddr, nQtyVIOStored, txid, n);
        }
        // nNewData harbors flag to distinguish input or output
        int nNewData = newInOut.Get();
        if (nNewData < 0)
        {
                return _Err("ExploreConnectOutput() : TSNH inout data negative",
                            strAddr, newInOut.GetID(), txid, n);
        }
        // The following loop
        //    1. determines whether the list for this address-tx pair exists
        //    2. ensures that the stored list has no duplicates
        //    3. ensures that the stored list is all for the same tx
        //    4. should all be in-memory and fast
        uint256 txidStored;  // inits to 0 (false)
        ExploreInOutList::storedlist_t::const_iterator ioit;
        for (ioit = iolist.vinouts.begin(); ioit != iolist.vinouts.end(); ++ioit)
        {
            // nOtherData harbors flag to distinguish input or output
            int nOtherData = (int)*ioit;
            // sanity check: no duplicates
            if (nOtherData == nNewData)
            {
                // this should never happen: output is already in list
                return _Err("ExploreConnectOutput() : TSNH output already listed",
                            strAddr, newInOut.GetID(), txid, n);
            }
            // It is slightly more expensive to read all the in-outs
            // but we need to do a sanity check. Also, this should be fast.
            uint256 txidOther;
            ExploreInOutLookup otherInOut(nOtherData);
            if (!ExploreReadInOutTxID(txdb, strAddr, otherInOut, txidOther))
            {
                return _Err("ExploreConnectOutput() : can't read listed in-out",
                            strAddr, otherInOut.GetID(), txid, n);
            }
            if (!txidStored)
            {
                txidStored = txidOther;
                if (txidStored != txid)
                {
                    nQtyVIO += 1;
                }
                if (!fDebugExplore)
                {
                    break;
                }
            }
            // sanity check: ensure all in-outs are from the same tx
            else if (txidOther != txidStored)
            {
                return _Err("ExploreConnectOutput() : in-out from different tx",
                            strAddr, otherInOut.GetID(), txidStored, n);
            }
        }
        // write the new index record if necessary
        if (nQtyVIO == (nQtyVIOStored + 1))
        {
            if (!exploredb.WriteAddrQty(ADDR_QTY_VIO, strAddr, nQtyVIO))
            {
                return _Err("ExploreConnectOutput() : can't write qty of txs",
                            strAddr, nQtyVIO, txid, n);
            }
            // new record means new vio
            iolist.Clear(nHeight, nVtx);
        }
        // sanity check: ensure counter was not incremented more than once
        else if (nQtyVIO > (nQtyVIOStored + 1))
        {
            // This should never happen: nQtyVIO incremented more than once
            return _Err("ExploreConnectOutput() : TSNH qty vios overincrement",
                        strAddr, nQtyVIO, txid, n);
        }
        // update or make a new record depending on qty vios
        iolist.vinouts.push_back(nNewData);
        if (!exploredb.WriteAddrList(ADDR_LIST_VIO, strAddr, nQtyVIO, iolist))
        {
            return _Err("ExploreConnectOutput() : can't write vio",
                        strAddr, nQtyVIO, txid, n);
        }

       /***************************************************************
        * 6. update the value in (new output increases value in)
        ***************************************************************/
        int64_t nValueIn;
        if (!exploredb.ReadAddrValue(ADDR_VALUEIN, strAddr, nValueIn))
        {
            return _Err("ExploreConnectOutput() : can't read addr value in",
                        strAddr, -1, txid, n);
        }
        nValueIn += nValue;
        if (!exploredb.WriteAddrValue(ADDR_VALUEIN, strAddr, nValueIn))
        {
            return _Err("ExploreConnectOutput() : can't write addr value in",
                        strAddr, -1, txid, n);
        }

      }  // ---- end money flow ----

       /***************************************************************
        * 7. update the balance address sets (for rich list, etc)
        ***************************************************************/
        set<string> setAddr;
        // no tracking of dust balances here
        if (nBalanceOld > nMaxDust)
        {
            if (!exploredb.ReadAddrSet(ADDR_SET_BAL, nBalanceOld, setAddr))
            {
                // This should never happen: no old balance
                return error("ExploreConnectOutput() : TSNH no balance set for %s",
                             strAddr.c_str());
            }
            // remove from its old set
            setAddr.erase(strAddr);
            if (setAddr.empty())
            {
                if (!exploredb.RemoveAddrSet(ADDR_SET_BAL, nBalanceOld))
                {
                    return error("ExploreConnectOutput() : can't remove addr set");
                }
                mapAddressBalancesAddRet.erase(nBalanceOld);
                setAddressBalancesRemoveRet.insert(nBalanceOld);
            }
            else
            {
                if (!exploredb.WriteAddrSet(ADDR_SET_BAL, nBalanceOld, setAddr))
                {
                    return error("ExploreConnectOutput() : can't write addr set");
                }
                mapAddressBalancesAddRet[nBalanceOld] = setAddr.size();
                setAddressBalancesRemoveRet.erase(nBalanceOld);
            }
        }
        // add to new set if non-dust
        //    (dust balances are not tracked this way)
        if (nBalanceNew > nMaxDust)
        {
            if (!exploredb.ReadAddrSet(ADDR_SET_BAL, nBalanceNew, setAddr))
            {
                return error("ExploreConnectOutput() : can't read addr set %s",
                             FormatMoney(nBalanceNew).c_str());
            }
            if (setAddr.insert(strAddr).second == false)
            {
                // This should never happen: address unexpectedly in set
                return error("ExploreConnectOutput() : TSNH address unexpectedly in set: %s",
                             strAddr.c_str());
            }
            if (!exploredb.WriteAddrSet(ADDR_SET_BAL, nBalanceNew, setAddr))
            {
                return error("ExploreConnectOutput() : can't write addr set");
            }
            mapAddressBalancesAddRet[nBalanceNew] = setAddr.size();
            setAddressBalancesRemoveRet.erase(nBalanceNew);
        }
    }
        break;
    // nonstandard
    case TX_NONSTANDARD:
    // musltisig
    case TX_MULTISIG:
    // qPoS (standard)
    case TX_PURCHASE1:
    case TX_PURCHASE4:
    case TX_SETOWNER:
    case TX_SETMANAGER:
    case TX_SETDELEGATE:
    case TX_SETCONTROLLER:
    case TX_ENABLE:
    case TX_DISABLE:
    case TX_SETMETA:
    // null data
    case TX_NULL_DATA:
    default:
        break;
    }  // switch
    return true;
}


bool ExploreConnectTx(CTxDB& txdb,
                      const CTransaction& tx,
                      const uint256& hashBlock,
                      const unsigned int nBlockTime,
                      const int nHeight,
                      const int nVtx)
{
    CExploreDB& exploredb = txdb.Explore();
    MapBalanceCounts mapAddressBalancesAdd;
    set<int64_t> setAddressBalancesRemove;

    map<uint256, CTxIndex> mapUnused;
    bool fInvalid;
    MapPrevTx mapInputs;
    if (!tx.FetchInputs(txdb, mapUnused, true, false, mapInputs, fInvalid))
    {
        // This should never happen: couldn't fetch inputs
        return error("ExploreConnectTx() : TSNH couldn't fetch inputs");
    }

    uint256 txid = tx.GetHash();

    int txflags = EXPLORE_TXFLAGS_NONE;

    // A coinstake or claim paying its owner's coins back is recorded as its
    // reward, not as money flow (see ExploreGetStakeReward): its UTXOs and
    // balance are kept as usual, and a single stake reward stands in for its
    // history entries.
    string strStaker;
    int nStakeVout = -1;
    int64_t nStakeReward = 0;
    const bool fStakeReward = ExploreGetStakeReward(tx, mapInputs, strStaker,
                                                nStakeVout, nStakeReward);
    const bool fMoneyFlow = !fStakeReward;

    vector<CTxOut> vPrevOut;
    if (tx.IsCoinBase())
    {
        txflags = EXPLORE_TXFLAGS_COINBASE;
    }
    else
    {
        if (tx.IsCoinStake())
        {
            txflags = EXPLORE_TXFLAGS_COINSTAKE;
        }
        for (unsigned int n = 0; n < tx.vin.size(); ++n)
        {
            ExploreConnectInput(txdb,
                                nHeight, nVtx,
                                tx, n, mapInputs, txid,
                                vPrevOut,
                                mapAddressBalancesAdd,
                                setAddressBalancesRemove,
                                fMoneyFlow);
        }
    }

    for (unsigned int n = 0; n < tx.vout.size(); ++n)
    {
        ExploreConnectOutput(txdb,
                             nHeight, nVtx,
                             tx, n, txid,
                             mapAddressBalancesAdd,
                             setAddressBalancesRemove,
                             fMoneyFlow);

        const CTxOut txOut = tx.vout[n];
        const CScript &script = txOut.scriptPubKey;
        txnouttype typetxo;
        vector<valtype> vSolutions;
        if (!Solver(script, typetxo, vSolutions))
        {
            continue;
        }
        switch (typetxo)
        {
        case TX_PUBKEY:
        case TX_PUBKEYHASH:
            break;
        case TX_CLAIM:
            txflags |= EXPLORE_TXFLAGS_CLAIM;
            break;
        case TX_SCRIPTHASH:
        // nonstandard
        case TX_NONSTANDARD:
        // musltisig
        case TX_MULTISIG:
            break;
        // qPoS (standard)
        case TX_PURCHASE1:
            txflags |= EXPLORE_TXFLAGS_PURCHASE1;
            break;
        case TX_PURCHASE4:
            txflags |= EXPLORE_TXFLAGS_PURCHASE4;
            break;
        case TX_SETOWNER:
            txflags |= EXPLORE_TXFLAGS_SETOWNER;
            break;
        case TX_SETMANAGER:
            txflags |= EXPLORE_TXFLAGS_SETMANAGER;
            break;
        case TX_SETDELEGATE:
            txflags |= EXPLORE_TXFLAGS_SETDELEGATE;
            break;
        case TX_SETCONTROLLER:
            txflags |= EXPLORE_TXFLAGS_SETCONTROLLER;
            break;
        case TX_ENABLE:
            txflags |= EXPLORE_TXFLAGS_ENABLE;
            break;
        case TX_DISABLE:
            txflags |= EXPLORE_TXFLAGS_DISABLE;
            break;
        case TX_SETMETA:
            txflags |= EXPLORE_TXFLAGS_SETMETA;
            break;
        // feeless
        case TX_FEEWORK:
            txflags |= EXPLORE_TXFLAGS_FEEWORK;
            break;
        // null data
        case TX_NULL_DATA:
        default:
            break;
        }  // switch
    }

    // a pure wash (reward 0) has nothing to show
    if (fStakeReward && (nStakeReward > 0))
    {
        if (!ExploreConnectReward(txdb, nHeight, nVtx, txid,
                                  strStaker, nStakeVout, nStakeReward))
        {
            return false;
        }
    }

    VecDest vFrom;
    ExploreGetDestinations(vPrevOut, vFrom);
    VecDest vTo;
    ExploreGetDestinations(tx.vout, vTo);

    ExploreTx txInfo(hashBlock, nBlockTime, nHeight, nVtx,
                     vFrom, vTo, txflags);

    exploredb.WriteExploreTx(txid, txInfo);

    // Movement index: append if this transaction moved value between parties.
    int64_t nMoveValue = 0;
    if (IsMovement(vFrom, vTo, nMoveValue))
    {
        int nQty = 0;
        exploredb.ReadMovementQty(nQty);
        nQty += 1;
        exploredb.WriteMovement(nQty, ExploreMovement(txid, nHeight, nMoveValue));
        exploredb.WriteMovementQty(nQty);
    }

    UpdateMapAddressBalances(mapAddressBalancesAdd,
                             setAddressBalancesRemove,
                             mapAddressBalances);

    return true;
}

// Connects one block's transactions to the explore index, and records the
// block as the index's best. All of it lands in one explore transaction:
// the caller's, when the txdb is in one (block connects during
// SetBestChain()), and otherwise one of its own (the Step 9 rebuild), so an
// interruption never leaves part of a block indexed.
bool ExploreConnectBlock(CTxDB& txdb, const CBlock *const block)
{
    const uint256 h = block->GetHash();

    CBlockMemIndex* pmemIndex;
    CMapBlockIndex::const_iterator mi = mapBlockIndex.find(h);
    if (mi != mapBlockIndex.end() && (*mi).second)
    {
        pmemIndex = (*mi).second;
    }
    else
    {
        return error("ExploreConnectBlock() : TSNH block not in index");
    }

    CDiskBlockIndex diskIndex;
    ReadDiskBlockIndex("ExploreConnectBlock", pmemIndex, diskIndex, &txdb);

    CExploreDB& exploredb = txdb.Explore();
    bool fOwnTxn = !exploredb.InTxn();
    if (fOwnTxn)
    {
        exploredb.TxnBegin();
    }

    int nVtx = 0;
    BOOST_FOREACH(const CTransaction& tx, block->vtx)
    {
        if (!ExploreConnectTx(txdb, tx, h,
                              diskIndex.nTime, diskIndex.nHeight, nVtx))
        {
            if (fOwnTxn)
            {
                exploredb.TxnAbort();
            }
            return false;
        }
        nVtx += 1;
    }

    if (!exploredb.WriteExploreBest(h, diskIndex.nHeight))
    {
        if (fOwnTxn)
        {
            exploredb.TxnAbort();
        }
        return error("ExploreConnectBlock() : WriteExploreBest failed");
    }

    if (fOwnTxn)
    {
        return exploredb.TxnCommit();
    }
    return true;
}

bool ExploreDisconnectOutput(CTxDB& txdb,
                             const CTransaction& tx,
                             const unsigned int n,
                             const uint256& txid,
                             MapBalanceCounts& mapAddressBalancesAddRet,
                             set<int64_t>& setAddressBalancesRemoveRet,
                             const bool fMoneyFlow)
{
    CExploreDB& exploredb = txdb.Explore();
    const CTxOut& txOut = tx.vout[n];
    const int64_t nValue = txOut.nValue;
    const CScript &script = txOut.scriptPubKey;
    txnouttype typetxo;
    vector<valtype> vSolutions;
    if (!Solver(script, typetxo, vSolutions))
    {
        // output has insoluble script -- skip
        // printf("DisonnectBlock() : output %u has insoluble script\n   %s\n",
        //        n, txid.ToString().c_str());
        return true;
    }
    switch (typetxo)
    {
    // standard destinations
    case TX_PUBKEY:
    case TX_PUBKEYHASH:
    case TX_CLAIM:
    case TX_SCRIPTHASH:
    {
        CTxDestination dest;
        if (!ExtractDestination(script, dest))
        {
            // This should never happen: scriptPubKey is bad?
            return error("ExploreDisconnectOutput() : TSNH scriptPubKey is bad");
        }

        string strAddr = CBitcoinAddress(dest).ToString();

       /***************************************************************
        * 1. remove the output lookup
        ***************************************************************/
        // fetch the OutputID
        int nOutputID = -1;
        if (!exploredb.ReadAddrLookup(ADDR_LOOKUP_OUTPUT, strAddr, txid, n,
                                                     nOutputID))
        {
            return _Err("ExploreDisconnectOutput() : can't read output ID",
                        strAddr, nOutputID, txid, n);
        }
        if (nOutputID < 1)
        {
            // This should never happen : invalid output ID
            return _Err("ExploreDisconnectOutput() : TSNH invalid output ID",
                        strAddr, nOutputID, txid, n);
        }
        // finalize removal of the lookup
        if (!exploredb.RemoveAddrLookup(ADDR_LOOKUP_OUTPUT, strAddr, txid, n))
        {
            return _Err("ExploreDisconnectOutput() : can't remove lookup",
                        strAddr, nOutputID, txid, n);
        }

       /***************************************************************
        * 2. remove the output
        ***************************************************************/
        int nQtyOutStored;
        if (!exploredb.ReadAddrQty(ADDR_QTY_OUTPUT, strAddr, nQtyOutStored))
        {
            return _Err("ExploreDisconnectOutput() : can't read qty outputs",
                        strAddr, nOutputID, txid, n);
        }
        if (nQtyOutStored != nOutputID)
        {
            // This should never happen : output ID mismatch
            return _Err("ExploreDisconnectOutput() : TSNH output ID mismatch",
                        strAddr, nOutputID, txid, n);
        }
        // for sanity: check that the explore db and chain are synced
        ExploreOutput storedOut;
        if (!exploredb.ReadAddrTx(ADDR_TX_OUTPUT, strAddr, nOutputID, storedOut))
        {
            return _Err("ExploreDisconnectOutput() : can't read output",
                        strAddr, nOutputID, txid, n);
        }
        if (storedOut.txid != txid)
        {
            // This should never happen, stored tx doesn't match
            return _Err("ExploreDisconnectOutput() : TSNH stored tx doesn't match",
                        strAddr, nOutputID, txid, n);
        }
        if (storedOut.vout != (int)n)
        {
            // This should never happen, stored n doesn't match output n
            return _Err("ExploreDisconnectOutput() : TSNH stored vout doesn't match",
                        strAddr, nOutputID, txid, n);
        }
        if (storedOut.IsSpent())
        {
            // This should never happne, stored output is spent
            return _Err("ExploreDisconnectOutput() : TSNH stored output is spent",
                        strAddr, nOutputID, txid, n);
        }
        // finalize removal
        if (!exploredb.RemoveAddrTx(ADDR_TX_OUTPUT, strAddr, nOutputID))
        {
            return _Err("ExploreDisconnectOutput() : can't remove output",
                        strAddr, nOutputID, txid, n);
        }
        int nQtyOutputs = nQtyOutStored - 1;
        // there is no desire to remove evidence of this address here,
        // so we don't test for 0 outputs, etc
        if (!exploredb.WriteAddrQty(ADDR_QTY_OUTPUT, strAddr, nQtyOutputs))
        {
            return _Err("ExploreDisconnectOutput() : can't write qty outputs",
                        strAddr, nQtyOutputs, txid, n);
        }

      // ---- money flow: skipped for a stake payout (see ExploreGetStakeReward) ----
      if (fMoneyFlow)
      {
       /***************************************************************
        * 3. remove the in-out
        ***************************************************************/
        // read the qty in-outs
        int nQtyInOuts;
        if (!exploredb.ReadAddrQty(ADDR_QTY_INOUT, strAddr, nQtyInOuts))
        {
            return _Err("ExploreDisconnectOutput() : can't read qty in-outs",
                        strAddr, nQtyInOuts, txid, n);
        }
        if (nQtyInOuts < 1)
        {
            // This should never happen: negative number of in-outs
            return _Err("ExploreDisconnectOutput() : TSNH no in-outs",
                        strAddr, nQtyInOuts, txid, n);
        }
        // read the in-out lookup
        ExploreInOutLookup storedInOut;
        if (!exploredb.ReadAddrTx(ADDR_TX_INOUT, strAddr, nQtyInOuts, storedInOut))
        {
            return _Err("ExploreDisconnectOutput() : can't read in-out",
                        strAddr, nQtyInOuts, txid, n);
        }
        if (storedInOut.GetID() != nQtyOutStored)
        {
            // This should never happen, stored tx doesn't match
            return _Err("ExploreDisconnectOutput() : TSNH stored in-out doesn't match",
                        strAddr, nQtyInOuts, txid, n);
        }
        if (!storedInOut.IsOutput())
        {
            // This should never happen, stored is not an output
            return _Err("ExploreDisconnectOutput() : TSNH stored is not an output",
                        strAddr, nQtyInOuts, txid, n);
        }
        // finalize removal
        if (!exploredb.RemoveAddrTx(ADDR_TX_INOUT, strAddr, nQtyInOuts))
        {
            return _Err("ExploreDisconnectOutput() : can't remove in-out",
                        strAddr, nQtyInOuts, txid, n);
        }
        nQtyInOuts -= 1;
        // there is no desire to remove evidence of this address here,
        // so we don't test for 0 outputs, etc
        if (!exploredb.WriteAddrQty(ADDR_QTY_INOUT, strAddr, nQtyInOuts))
        {
            return _Err("ExploreDisconnectOutput() : can't write qty in-outs",
                        strAddr, nQtyInOuts, txid, n);
        }
        if (fDebugExplore && !fReindexExplore)
        {
            printf("EXPLORE disconnecting OUTPUT in-out (%d)\n"
                   "   %s - %d\n   %d:%s\n",
                   nQtyInOuts,
                   strAddr.c_str(), nQtyOutStored,
                   n, txid.GetHex().c_str());
        }

       /***************************************************************
        * 4. remove the in-out from the iolist (vector of in-outs)
        ***************************************************************/
        // read the index (qty txs)
        int nQtyVIO;
        if (!exploredb.ReadAddrQty(ADDR_QTY_VIO, strAddr, nQtyVIO))
        {
            return _Err("ExploreDisconnectOutput() : can't read qty vios",
                        strAddr, nQtyVIO, txid, n);
        }
        // sanity checks: (1) must be a tx to update, (2) no negative txs
        if (nQtyVIO == 0)
        {
            // This should never happen: no txs
            return _Err("ExploreDisconnectOutput() : TSNH no txs",
                        strAddr, nQtyVIO, txid, n);
        }
        else if (nQtyVIO < 0)
        {
            // This should never happen: negative number of txs
            return _Err("ExploreDisconnectOutput() : TSNH negative txs",
                        strAddr, nQtyVIO, txid, n);
        }
        // read the vio
        ExploreInOutList iolist;
        if (!exploredb.ReadAddrList(ADDR_LIST_VIO, strAddr, nQtyVIO, iolist))
        {
            return _Err("ExploreDisconnectOutput() : can't read vio",
                        strAddr, nQtyVIO, txid, n);
        }
        // sanity check: vio should not be empty
        if (iolist.vinouts.empty())
        {
            // This should never happen: vio is empty
            return _Err("ExploreDisconnectOutput() : TSNH vio is empty",
                        strAddr, nQtyVIO, txid, n);
        }
        // sanity check: last of iolist should be same as the current vio index
        if (storedInOut.Get() != iolist.vinouts.back())
        {
            // This should never happen: vio is inconsistent
            return _Err("ExploreDisconnectOutput() : TSNH vio inconsistent",
                        strAddr, nQtyVIO, txid, n);
        }
        // pop the most recent vio
        iolist.vinouts.pop_back();
        // last vio of the list, erase the current vio and decrement the index
        if (iolist.vinouts.empty())
        {
            if (!exploredb.RemoveAddrList(ADDR_LIST_VIO, strAddr, nQtyVIO))
            {
                // This should never happen: can not remove vio record
                return _Err("ExploreDisconnectOutput() : TSNH can't remove vio",
                            strAddr, nQtyVIO, txid, n);
            }
            nQtyVIO -= 1;
            if (!exploredb.WriteAddrQty(ADDR_QTY_VIO, strAddr, nQtyVIO))
            {
                // This should never happen: can't write qty vios
                return _Err("ExploreDisconnectOutput() : TSNH can't write qty vios",
                            strAddr, nQtyVIO, txid, n);
            }
        }
        // vio still has in-outs, keep it around
        else
        {
            if (!exploredb.WriteAddrList(ADDR_LIST_VIO, strAddr, nQtyVIO, iolist))
            {
                // This should never happen: can't write the vio
                return _Err("ExploreDisconnectOutput() : TSNH can't write vio",
                            strAddr, nQtyVIO, txid, n);
            }
        }

      }  // ---- end money flow ----

       /***************************************************************
        * 5. update the balance
        ***************************************************************/
        int64_t nBalanceOld;
        if (!exploredb.ReadAddrValue(ADDR_BALANCE, strAddr, nBalanceOld))
        {
            return _Err("ExploreDisconnectOutput() : can't read addr balance",
                        strAddr, -1, txid, n);
        }
        if (nValue > nBalanceOld)
        {
            // This should never happen: output value exceeds balance
            return _Err("ExploreDisconnectOutput() : TSNH output value exceeds balance",
                        strAddr, -1, txid, n);
        }
        int64_t nBalanceNew = nBalanceOld - nValue;
        // no desire to remove evidence of this address here, even if no balance
        if (!exploredb.WriteAddrValue(ADDR_BALANCE, strAddr, nBalanceNew))
        {
            return _Err("ExploreDisconnectOutput() : can't write addr balance",
                        strAddr, -1, txid, n);
        }

       /***************************************************************
        * 6. update the value in (removed output decreases value in)
        ***************************************************************/
      if (fMoneyFlow)  // skipped for a stake payout, like steps 3 and 4
      {
        int64_t nValueIn;
        if (!exploredb.ReadAddrValue(ADDR_VALUEIN, strAddr, nValueIn))
        {
            return _Err("ExploreDisconnectOutput() : can't read addr value in",
                        strAddr, -1, txid, n);
        }
        if (nValue > nValueIn)
        {
            // This should never happen: output value exceeds address value in
            return _Err("ExploreDisconnectOutput() : TSNH output value exceeds value in",
                        strAddr, -1, txid, n);
        }
        nValueIn -= nValue;
        // no desire to remove evidence of this address here, even if no value in
        if (!exploredb.WriteAddrValue(ADDR_VALUEIN, strAddr, nValueIn))
        {
            return _Err("ExploreDisconnectOutput() : can't write addr value in",
                        strAddr, -1, txid, n);
        }

      }

       /***************************************************************
        * 7. update the balance sets (for rich list, etc)
        ***************************************************************/
        set<string> setAddr;
        // no tracking of dust balances here
        if (nBalanceOld > nMaxDust)
        {
            if (!exploredb.ReadAddrSet(ADDR_SET_BAL, nBalanceOld, setAddr))
            {
                // This should never happen: no old balance
                return error("ExploreDisconnectOutput() : TSNH no balance set for %s",
                             strAddr.c_str());
            }
            // remove from its old set
            setAddr.erase(strAddr);
            if (setAddr.empty())
            {
                if (!exploredb.RemoveAddrSet(ADDR_SET_BAL, nBalanceOld))
                {
                    return error("ExploreDisconnectOutput() : can't remove addr set");
                }
                mapAddressBalancesAddRet.erase(nBalanceOld);
                setAddressBalancesRemoveRet.insert(nBalanceOld);
            }
            else
            {
                if (!exploredb.WriteAddrSet(ADDR_SET_BAL, nBalanceOld, setAddr))
                {
                    return error("ExploreDisconnectOutput() : can't write addr set");
                }
                mapAddressBalancesAddRet[nBalanceOld] = setAddr.size();
                setAddressBalancesRemoveRet.erase(nBalanceOld);
            }
            // add to new set if non-dust
            //    (dust balances are not tracked this way)
            if (nBalanceNew > nMaxDust)
            {
                if (!exploredb.ReadAddrSet(ADDR_SET_BAL, nBalanceNew, setAddr))
                {
                    return error("ExploreDisconnectOutput() : can't read addr set %s",
                                 FormatMoney(nBalanceNew).c_str());
                }
                if (setAddr.insert(strAddr).second == false)
                {
                    // This should never happen: address unexpectedly in set
                    return error("ExploreDisconnectOutput() : TSNH address unexpectedly in set: %s",
                                 strAddr.c_str());
                }
                if (!exploredb.WriteAddrSet(ADDR_SET_BAL, nBalanceNew, setAddr))
                {
                    return error("ExploreDisconnectOutput() : can't write addr set");
                }
                mapAddressBalancesAddRet[nBalanceNew] = setAddr.size();
                setAddressBalancesRemoveRet.erase(nBalanceNew);
            }
        }
    }
        break;
    // nonstandard
    case TX_NONSTANDARD:
    // musltisig
    case TX_MULTISIG:
    // qPoS (standard)
    case TX_PURCHASE1:
    case TX_PURCHASE4:
    case TX_SETOWNER:
    case TX_SETMANAGER:
    case TX_SETDELEGATE:
    case TX_SETCONTROLLER:
    case TX_ENABLE:
    case TX_DISABLE:
    case TX_SETMETA:
    // null data
    case TX_NULL_DATA:
    default:
        break;
    }  // switch
    return true;
}

bool ExploreDisconnectInput(CTxDB& txdb,
                            const CTransaction& tx,
                            const unsigned int n,
                            const MapPrevTx& mapInputs,
                            const uint256& txid,
                            MapBalanceCounts& mapAddressBalancesAddRet,
                            set<int64_t>& setAddressBalancesRemoveRet,
                            const bool fMoneyFlow)
{
    CExploreDB& exploredb = txdb.Explore();
    const CTxIn& txIn = tx.vin[n];
    const CTxOut txOut = GetOutputFor(txIn, mapInputs);
    const int64_t nValue = txOut.nValue;
    const CScript &script = txOut.scriptPubKey;
    txnouttype typetxo;
    vector<valtype> vSolutions;
    if (!Solver(script, typetxo, vSolutions))
    {
        // this should never happen: input has insoluble script
        return error("ExploreDisconnectInput() : TSNH input %u has insoluble script: %s\n", n,
                     txid.ToString().c_str());
    }
    switch (typetxo)
    {
    // standard destinations
    case TX_PUBKEY:
    case TX_PUBKEYHASH:
    case TX_CLAIM:
    case TX_SCRIPTHASH:
    {
        CTxDestination dest;
        if (!ExtractDestination(script, dest))
        {
            // This should never happen: scriptPubKey is bad?
            return error("ExploreDisconnectInput() : TSNH scriptPubKey is bad");
        }

        string strAddr = CBitcoinAddress(dest).ToString();
       /***************************************************************
        * 1. remove the input
        ***************************************************************/
        int nQtyInStored;
        if (!exploredb.ReadAddrQty(ADDR_QTY_INPUT, strAddr, nQtyInStored))
        {
            return _Err("ExploreDisconnectInput() : can't read qty inputs",
                        strAddr, nQtyInStored, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (nQtyInStored < 1)
        {
            // This should never happen: no input found
            return _Err("ExploreDisconnectInput() : TSNH no input found",
                        strAddr, nQtyInStored, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // for sanity: check that db and chain are synced
        ExploreInput storedIn;
        if (!exploredb.ReadAddrTx(ADDR_TX_INPUT, strAddr, nQtyInStored, storedIn))
        {
            return _Err("ExploreDisconnectInput() : can't read input",
                        strAddr, nQtyInStored, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (storedIn.txid != txid)
        {
            // This should never happen, stored tx doesn't match input tx
            return _Err("ExploreDisconnectInput() : TSNH stored input tx doesn't match",
                        strAddr, nQtyInStored, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (storedIn.vin != (int)n)
        {
            // This should never happen, stored doesn't match input n
            return _Err("ExploreDisconnectInput() : TSNH stored input n doesn't match",
                        strAddr, nQtyInStored, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // finalize removal
        if (!exploredb.RemoveAddrTx(ADDR_TX_INPUT, strAddr, nQtyInStored))
        {
            return _Err("ExploreDisconnectInput() : can't remove input",
                        strAddr, nQtyInStored, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        int nQtyInputs = nQtyInStored - 1;
        // no need to remove evidence of this address here even if balance is 0
        if (!exploredb.WriteAddrQty(ADDR_QTY_INPUT, strAddr, nQtyInputs))
        {
            return _Err("ExploreDisconnectInput() : can't write qty of inputs",
                        strAddr, nQtyInputs, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }


      // ---- money flow: skipped for a stake payout (see ExploreGetStakeReward) ----
      if (fMoneyFlow)
      {
       /***************************************************************
        * 2. remove the in-out
        ***************************************************************/
        int nQtyInOuts;
        if (!exploredb.ReadAddrQty(ADDR_QTY_INOUT, strAddr, nQtyInOuts))
        {
            return _Err("ExploreDisconnectInput() : can't read qty in-outs",
                        strAddr, nQtyInOuts, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (nQtyInOuts < 1)
        {
            // This should never happen : no in-outs
            return _Err("ExploreDisconnectInput() : TSNH no in-outs found",
                        strAddr, nQtyInOuts, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // for sanity: check that the explore db and chain are synced
        ExploreInOutLookup storedInOut;
        if (!exploredb.ReadAddrTx(ADDR_TX_INOUT, strAddr, nQtyInOuts, storedInOut))
        {
            return _Err("ExploreDisconnectInput() : can't read in-out",
                        strAddr, nQtyInOuts, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (storedInOut.GetID() != nQtyInStored)
        {
            // This should never happen, stored tx doesn't match
            return _Err("ExploreDisconnectInput() : TSNH stored in-out doesn't match",
                        strAddr, nQtyInOuts, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (!storedInOut.IsInput())
        {
            // This should never happen, stored is not an input
            return _Err("ExploreDisconnectInput() : TSNH stored is not an input",
                        strAddr, nQtyInOuts, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // finalize removal
        if (!exploredb.RemoveAddrTx(ADDR_TX_INOUT, strAddr, nQtyInOuts))
        {
            return _Err("ExploreDisconnectInput() : can't remove in-out",
                        strAddr, nQtyInOuts, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        nQtyInOuts -= 1;
        // there is no desire to remove evidence of this address here,
        // so we don't test for 0 outputs, etc
        if (!exploredb.WriteAddrQty(ADDR_QTY_INOUT, strAddr, nQtyInOuts))
        {
            return _Err("ExploreDisconnectInput() : can't write qty in-outs",
                        strAddr, nQtyInOuts, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (fDebugExplore && !fReindexExplore)
        {
            printf("EXPLORE disconnecting INPUT in-out (%d)\n"
                   "   %s - %d\n   %d:%s\n",
                   nQtyInOuts,
                   strAddr.c_str(), nQtyInStored,
                   n, txid.GetHex().c_str());
        }

       /***************************************************************
        * 3. remove the in-out from the iolist (vector of in-outs)
        ***************************************************************/
        // read the index (qty txs)
        int nQtyVIO;
        if (!exploredb.ReadAddrQty(ADDR_QTY_VIO, strAddr, nQtyVIO))
        {
            return _Err("ExploreDisconnectInput() : can't read qty vios",
                        strAddr, nQtyVIO, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // sanity checks: (1) must be a tx to update, (2) no negative txs
        if (nQtyVIO == 0)
        {
            // This should never happen: no txs
            return _Err("ExploreDisconnectInput() : TSNH no txs",
                        strAddr, nQtyVIO, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        else if (nQtyVIO < 0)
        {
            // This should never happen: negative number of txs
            return _Err("ExploreDisconnectInput() : TSNH negative txs",
                        strAddr, nQtyVIO, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // read the vio
        ExploreInOutList iolist;
        if (!exploredb.ReadAddrList(ADDR_LIST_VIO, strAddr, nQtyVIO, iolist))
        {
            return _Err("ExploreDisconnectInput() : can't read vio",
                        strAddr, nQtyVIO, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // sanity check: vio should not be empty
        if (iolist.vinouts.empty())
        {
            // This should never happen: vio is empty
            return _Err("ExploreDisconnectInput() : TSNH vio is empty",
                        strAddr, nQtyVIO, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // sanity check: last of iolist should be same as the current vio index
        if (storedInOut.Get() != iolist.vinouts.back())
        {
            // This should never happen: vio is inconsistent
            return _Err("ExploreDisconnectInput() : TSNH vio inconsistent",
                        strAddr, nQtyVIO, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // pop the most recent vio
        iolist.vinouts.pop_back();
        // last vio of the list, erase the current vio and decrement the index
        if (iolist.vinouts.empty())
        {
            if (!exploredb.RemoveAddrList(ADDR_LIST_VIO, strAddr, nQtyVIO))
            {
                // This should never happen: can not remove vio record
                return _Err("ExploreDisconnectInput() : TSNH can't remove vio",
                            strAddr, nQtyVIO, txid, n,
                            txIn.prevout.hash, txIn.prevout.n);
            }
            nQtyVIO -= 1;
            if (!exploredb.WriteAddrQty(ADDR_QTY_VIO, strAddr, nQtyVIO))
            {
                // This should never happen: can't write qty vios
                return _Err("ExploreDisconnectInput() : TSNH can't write qty vios",
                            strAddr, nQtyVIO, txid, n,
                            txIn.prevout.hash, txIn.prevout.n);
            }
        }
        // vio still has in-outs, keep it around
        else
        {
            if (!exploredb.WriteAddrList(ADDR_LIST_VIO, strAddr, nQtyVIO, iolist))
            {
                // This should never happen: can't write the vio
                return _Err("ExploreDisconnectInput() : TSNH can't write vio",
                            strAddr, nQtyVIO, txid, n,
                            txIn.prevout.hash, txIn.prevout.n);
            }
        }

      }  // ---- end money flow ----

       /***************************************************************
        * 4. mark the prevout as unspent
        ***************************************************************/
        // lookup the OutputID
        int nOutputID = -1;
        if (!exploredb.ReadAddrLookup(ADDR_LOOKUP_OUTPUT,
                                 strAddr, txIn.prevout.hash, txIn.prevout.n,
                                 nOutputID))
        {
            return _Err("ExploreDisconnectInput() : can't read output ID",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (nOutputID < 1)
        {
            // This should never happen : invalid output ID
            return _Err("ExploreDisconnectInput() : invalid output ID",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // for sanity: check that the explore db and chain are synced
        ExploreOutput storedOut;
        if (!exploredb.ReadAddrTx(ADDR_TX_OUTPUT, strAddr, nOutputID, storedOut))
        {
            return _Err("ExploreDisconnectInput() : can't read output",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (storedOut.txid != txIn.prevout.hash)
        {
            // This should never happen, stored txid doesn't match
            return _Err("ExploreDisconnectInput() : TSNH stored txid doesn't match",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (storedOut.vout != (int)txIn.prevout.n)
        {
            // This should never happen, stored vout doesn't match output n
            return _Err("ExploreDisconnectInput() : TSNH stored vout doesn't match",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (storedOut.next_txid != txid)
        {
            // This should never happen, stored next_txid doesn't match txid
            return _Err("ExploreDisconnectInput() : TSNH stored next_txid doesn't match",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (storedOut.next_vin != (int)n)
        {
            // This should never happen, stored next_vin doesn't match output n
            return _Err("ExploreDisconnectInput() : TSNH stored next_vin doesn't match",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        if (storedOut.IsUnspent())
        {
            // This should never happen (and is redundant), stored prev output is unspent
            return _Err("ExploreDisconnectInput() : TSNH stored prev output is unspent",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        // write the prev output as unspent
        storedOut.Unspend();
        if (!exploredb.WriteAddrTx(ADDR_TX_OUTPUT, strAddr, nOutputID, storedOut))
        {
            return _Err("ExploreDisconnectInput() : can't write output as spent",
                        strAddr, nOutputID, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }

       /***************************************************************
        * 5. update the balance
        ***************************************************************/
        int64_t nBalanceOld;
        if (!exploredb.ReadAddrValue(ADDR_BALANCE, strAddr, nBalanceOld))
        {
            return _Err("ExploreDisconnectTx() : can't read addr balance",
                        strAddr, -1, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        int64_t nBalanceNew = nBalanceOld + nValue;
        if (!exploredb.WriteAddrValue(ADDR_BALANCE, strAddr, nBalanceNew))
        {
            return _Err("ExploreDisconnectInput() : can't write addr balance",
                        strAddr, -1, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }

       /***************************************************************
        * 6. update the value out (removed input decreases value out)
        ***************************************************************/
      if (fMoneyFlow)  // skipped for a stake payout, like steps 2 and 3
      {
        int64_t nValueOut;
        if (!exploredb.ReadAddrValue(ADDR_VALUEOUT, strAddr, nValueOut))
        {
            return _Err("ExploreDisconnectInput() : can't read addr value out",
                        strAddr, -1, txid, n);
        }
        if (nValue > nValueOut)
        {
            // This should never happen: output value exceeds address value out
            return _Err("ExploreDisconnectInput() : TSNH prev output value exceeds value out",
                        strAddr, -1, txid, n,
                        txIn.prevout.hash, txIn.prevout.n);
        }
        nValueOut -= nValue;
        // don't remove evidence of this address here, even if no value out
        if (!exploredb.WriteAddrValue(ADDR_VALUEOUT, strAddr, nValueOut))
        {
            return _Err("ExploreDisconnectInput() : can't write addr value out",
                        strAddr, -1, txid, n);
        }

      }

       /***************************************************************
        * 7. update the balance address sets (for rich list, etc)
        ***************************************************************/
        set<string> setAddr;
        // no tracking of dust balances here
        if (nBalanceOld > nMaxDust)
        {
            if (!exploredb.ReadAddrSet(ADDR_SET_BAL, nBalanceOld, setAddr))
            {
                // This should never happen: no old balance
                return error("ExploreDisconnectInput() : TSNH no balance set for %s",
                             strAddr.c_str());
            }
            // remove from its old set
            setAddr.erase(strAddr);
            if (setAddr.empty())
            {
                if (!exploredb.RemoveAddrSet(ADDR_SET_BAL, nBalanceOld))
                {
                    return error("ExploreDisconnectInput() : can't remove addr set");
                }
                mapAddressBalancesAddRet.erase(nBalanceOld);
                setAddressBalancesRemoveRet.insert(nBalanceOld);
            }
            else
            {
                if (!exploredb.WriteAddrSet(ADDR_SET_BAL, nBalanceOld, setAddr))
                {
                    return error("ExploreDisconnectInput() : can't write addr set");
                }
                mapAddressBalancesAddRet[nBalanceOld] = setAddr.size();
                setAddressBalancesRemoveRet.erase(nBalanceOld);
            }
        }
        // add to new set if non-dust
        //    (dust balances are not tracked this way)
        if (nBalanceNew > nMaxDust)
        {
            if (!exploredb.ReadAddrSet(ADDR_SET_BAL, nBalanceNew, setAddr))
            {
                return error("ExploreDisconnectInput() : can't read addr set %s",
                             FormatMoney(nBalanceNew).c_str());
            }
            if (setAddr.insert(strAddr).second == false)
            {
                // This should never happen: address unexpectedly in set
                return error("ExploreDisconnectInput() : TSNH address unexpectedly in set: %s",
                             strAddr.c_str());
            }
            if (!exploredb.WriteAddrSet(ADDR_SET_BAL, nBalanceNew, setAddr))
            {
                return error("ExploreDisconnectInput() : can't write addr set");
            }
            mapAddressBalancesAddRet[nBalanceNew] = setAddr.size();
            setAddressBalancesRemoveRet.erase(nBalanceNew);
        }
    }
        break;
    // nonstandard
    case TX_NONSTANDARD:
    // musltisig
    case TX_MULTISIG:
    // qPoS (standard)
    case TX_PURCHASE1:
    case TX_PURCHASE4:
    case TX_SETOWNER:
    case TX_SETMANAGER:
    case TX_SETDELEGATE:
    case TX_SETCONTROLLER:
    case TX_ENABLE:
    case TX_DISABLE:
    case TX_SETMETA:
    // null data
    case TX_NULL_DATA:
    default:
        break;
    }  // switch
    return true;
}

bool ExploreDisconnectTx(CTxDB& txdb, const CTransaction &tx)
{
    CExploreDB& exploredb = txdb.Explore();
    MapBalanceCounts mapAddressBalancesAdd;
    set<int64_t> setAddressBalancesRemove;

    map<uint256, CTxIndex> mapUnused;
    bool fInvalid;
    MapPrevTx mapInputs;
    if (!tx.FetchInputs(txdb, mapUnused, true, false, mapInputs, fInvalid))
    {
        // This should never happen: couldn't fetch inputs
        return error("ExploreDisconnectTx() : TSNH couldn't fetch inputs");
    }

    uint256 txid = tx.GetHash();

    // Movement index: pop this transaction if it is the most recent entry.
    //
    // Disconnection runs in exact reverse of connection -- blocks unwind from
    // the tip, and ExploreDisconnectBlock walks a block's transactions with
    // BOOST_REVERSE_FOREACH -- so a transaction that was indexed is
    // necessarily the last record. Matching on txid rather than recomputing
    // IsMovement() means the two paths cannot disagree about what qualified,
    // which is what would silently desynchronise the counter.
    {
        int nQty = 0;
        exploredb.ReadMovementQty(nQty);
        if (nQty > 0)
        {
            ExploreMovement move;
            if (exploredb.ReadMovement(nQty, move) && (move.txid == txid))
            {
                exploredb.RemoveMovement(nQty);
                exploredb.WriteMovementQty(nQty - 1);
            }
        }
    }

    // Mirror the connect-time stake payout decision (see ExploreConnectTx). It
    // depends only on the tx and the outputs it spends, so it comes out the
    // same. The reward was connected last, so it is removed first.
    string strStaker;
    int nStakeVout = -1;
    int64_t nStakeReward = 0;
    const bool fStakeReward = ExploreGetStakeReward(tx, mapInputs, strStaker,
                                                nStakeVout, nStakeReward);
    const bool fMoneyFlow = !fStakeReward;
    if (fStakeReward && (nStakeReward > 0))
    {
        if (!ExploreDisconnectReward(txdb, txid, strStaker,
                                     nStakeVout, nStakeReward))
        {
            return false;
        }
    }

    // outputs (iterate backwards)
    for (int n = tx.vout.size() - 1; n >= 0; --n)
    {

        ExploreDisconnectOutput(txdb, tx, (unsigned int)n, txid,
                                mapAddressBalancesAdd,
                                setAddressBalancesRemove,
                                fMoneyFlow);
    }

    if (!tx.IsCoinBase())
    {
        // inputs (iterate backwards)
        for (int n = tx.vin.size() - 1; n >= 0; --n)
        {
            ExploreDisconnectInput(txdb, tx, (unsigned int)n, mapInputs, txid,
                                   mapAddressBalancesAdd,
                                   setAddressBalancesRemove,
                                   fMoneyFlow);
        }
    }

    exploredb.RemoveExploreTx(txid);

    UpdateMapAddressBalances(mapAddressBalancesAdd,
                             setAddressBalancesRemove,
                             mapAddressBalances);

    return true;
}


// The reverse of ExploreConnectBlock(), leaving the block's parent as the
// index's best. Always runs inside the txdb's transaction (DisconnectBlock()
// is only reached from Reorganize()), but makes its own if not.
bool ExploreDisconnectBlock(CTxDB& txdb, const CBlock *const block)
{
    CMapBlockIndex::const_iterator mi = mapBlockIndex.find(block->hashPrevBlock);
    if ((mi == mapBlockIndex.end()) || !(*mi).second)
    {
        return error("ExploreDisconnectBlock() : TSNH no parent in index");
    }
    CDiskBlockIndex diskIndexPrev;
    ReadDiskBlockIndex("ExploreDisconnectBlock", (*mi).second,
                       diskIndexPrev, &txdb);

    CExploreDB& exploredb = txdb.Explore();
    bool fOwnTxn = !exploredb.InTxn();
    if (fOwnTxn)
    {
        exploredb.TxnBegin();
    }

    // iterate backwards through everything on the disconnect
    BOOST_REVERSE_FOREACH(const CTransaction& tx, block->vtx)
    {
        if (!ExploreDisconnectTx(txdb, tx))
        {
            if (fOwnTxn)
            {
                exploredb.TxnAbort();
            }
            return false;
        }
    }

    if (!exploredb.WriteExploreBest(block->hashPrevBlock,
                                    diskIndexPrev.nHeight))
    {
        if (fOwnTxn)
        {
            exploredb.TxnAbort();
        }
        return error("ExploreDisconnectBlock() : WriteExploreBest failed");
    }

    if (fOwnTxn)
    {
        return exploredb.TxnCommit();
    }
    return true;
}

