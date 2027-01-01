// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2014-2018 Stealth R&D LLC
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "alert.h"
#include "checkpoints.h"
#include "txdb-leveldb.h"
#include "exploredb-leveldb.h"
#include "net.h"
#include "init.h"
#include "key.h"
#include "ui_interface.h"
#include "kernel.h"
#include "QPRegistry.hpp"
#include "explore.hpp"
#include "stealthaddress.h"
#include "chainparams.hpp"
#include <boost/algorithm/string/replace.hpp>
#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <boost/random/mersenne_twister.hpp>
#include <boost/random/uniform_int_distribution.hpp>

using namespace std;


//
// Global state
//



unsigned char pchMessageStart[4] = {
                 chainParams.pchMessageStartMainNet[0],
                 chainParams.pchMessageStartMainNet[1],
                 chainParams.pchMessageStartMainNet[2],
                 chainParams.pchMessageStartMainNet[3] };



extern map<txnouttype, QPKeyType> mapQPoSKeyTypes;

CCriticalSection cs_setpwalletRegistered;
set<CWallet*> setpwalletRegistered;

CCriticalSection cs_main;

CTxMemPool mempool;
unsigned int nTransactionsUpdated = 0;

CMapBlockIndex mapBlockIndex;
CMapBlockLookup mapBlockLookup;

set<pair<COutPoint, unsigned int> > setStakeSeen;
uint256 hashGenesisBlock = chainParams.hashGenesisBlockMainNet;
static CBigNum bnProofOfWorkLimit = chainParams.bnProofOfWorkLimitMainNet;
static CBigNum bnProofOfStakeLimit = chainParams.bnProofOfStakeLimitMainNet;


unsigned int nStakeMinAge = chainParams.nStakeMinAgeMainNet;
unsigned int nStakeMaxAge = chainParams.nStakeMaxAgeMainNet;
unsigned int nStakeTargetSpacing = chainParams.nTargetSpacingMainNet;

int nCoinbaseMaturity = chainParams.nCoinbaseMaturityMainNet;
CBlockMemIndex* pmemIndexGenesisBlock = NULL;
CBlockIndex* pindexGenesisBlock = NULL;
int nBestHeight = -1;
CBigNum bnBestChainTrust = 0;
CBigNum bnBestInvalidTrust = 0;
uint256 hashBestChain = 0;
CBlockMemIndex* pmemIndexBest = NULL;
CBlockIndex* pindexBest = NULL;
int64_t nTimeBestReceived = 0;


CMedianFilter<int> cPeerBlockCounts(5, 0); // Amount of blocks that other nodes claim to have




map<uint256, CBlock*> mapOrphanBlocks;
multimap<uint256, CBlock*> mapOrphanBlocksByPrev;
set<pair<COutPoint, unsigned int> > setStakeSeenOrphan;
map<uint256, uint256> mapProofOfStake;

map<uint256, CDataStream*> mapOrphanTransactions;
map<uint256, map<uint256, CDataStream*> > mapOrphanTransactionsByPrev;

// Constant stuff for coinbase transactions we create:
CScript COINBASE_FLAGS;

double dHashesPerSec;
int64_t nHPSTimerStart;

// Settings
int64_t nTransactionFee = chainParams.MIN_TX_FEE;
int64_t nReserveBalance = 0;


//////////////////////////////////////////////////////////////////////////////
//
// network
//

int GetMinPeerProtoVersion(int nHeight)
{
    static const map<int, int>::const_iterator
        b = chainParams.mapProtocolVersions.begin();
    static const map<int, int>::const_iterator
        e = chainParams.mapProtocolVersions.end();
    assert(b != e);

    int nVersion = b->second;
    int nFork = GetFork(nHeight);
    // we can do it this way because maps are sorted
    for (map<int, int>::const_iterator it = b; it != e; ++it)
    {
        if (it->first > nFork)
        {
            break;
        }
        nVersion = it->second;
    }
    return nVersion;
}

//////////////////////////////////////////////////////////////////////////////
//
// block creation
//

const char* DescribeBlockCreationResult(BlockCreationResult r)
{
    switch (r)
    {
        case BLOCKCREATION_OK: return "OK";
        case BLOCKCREATION_QPOS_IN_REPLAY: return "QPoS In Replay";
        case BLOCKCREATION_NOT_CURRENTSTAKER: return "Not Current Staker";
        case BLOCKCREATION_QPOS_BLOCK_EXISTS: return "QPoS Block Exists";
        case BLOCKCREATION_INSTANTIATION_FAIL: return "Instantiation Fail";
        case BLOCKCREATION_REGISTRY_FAIL: return "Registry Fail";
        case BLOCKCREATION_PURCHASE_FAIL: return "Purchase Fail";
        case BLOCKCREATION_CLAIM_FAIL: return "Claim Fail";
        case BLOCKCREATION_PROOFTYPE_FAIL: return "Prooftype Fail";
    }
    return NULL;
}

//////////////////////////////////////////////////////////////////////////////
//
// block spacing
//
int GetTargetSpacing(const int nHeight)
{
    static const int SPACING_M = chainParams.nTargetSpacingMainNet;
    static const int SPACING_T = chainParams.nTargetSpacingTestNet;
    if (GetFork(nHeight) < XST_FORKQPOS)
    {
        if (fTestNet)
        {
            return SPACING_T;
        }
        else
        {
            return SPACING_M;
        }
    }
    return QP_TARGET_SPACING;
}

//////////////////////////////////////////////////////////////////////////////
//
// forks
//

// A fork is known if a nonsequential block has a known predecessor.
//    Assuming quick resolution, some tolerance for forks is healthy.
//    However, allowing a known fork to grow indefinitely poses
//    problems for resource usage, consensus, and double spending.
//    So it is necessary to ban nodes broadcasting alternative chains
//    (long running forks) after they grow to an unreasonable length.
// Returns true if a fork is too long.
bool CheckForkTooLong(const CBlockIndex* const pindexFork,
                      const CBlock* const pblock)
{
    bool fTooLong = false;
    if (pindexFork)
    {
        // sanity check
        if (pindexFork->nHeight > nBestHeight)
        {
            // this should never happen: fork is after best block
           printf("TSNH: fork is higher than best:\n  fork: %s\n  best: %s\n",
                  pindexFork->GetBlockHash().ToString().c_str(),
                  hashBestChain.ToString().c_str());
           throw runtime_error("TSNH: Fork is higher than best.");
        }
        int nForkLength = nBestHeight - pindexFork->nHeight;
        if (nForkLength > chainParams.MAX_FORK_LENGTH)
        {
            printf("CheckForkLenghth(): fork too long (%d)\n  %s\n",
                   nForkLength,
                   pblock->GetHash().ToString().c_str());
            fTooLong = true;
        }
    }
    return fTooLong;
}

bool CheckForkTooLong(const CBlockMemIndex* const pmemIndexFork,
                      const CBlock* const pblock, CTxDB* ptxdb = nullptr)
{
    bool fTooLong = false;
    if (pmemIndexFork)
    {
        CDiskBlockIndex diskIndexFork;
        ReadDiskBlockIndex("CheckForkTooLong",
                           pmemIndexFork,
                           diskIndexFork,
                           ptxdb);
        fTooLong = CheckForkTooLong(&diskIndexFork, pblock);
    }
    return fTooLong;
}


//////////////////////////////////////////////////////////////////////////////
//
// dispatching functions
//

// These functions dispatch to one or all registered wallets

void RegisterWallet(CWallet* pwalletIn)
{
    {
        LOCK(cs_setpwalletRegistered);
        setpwalletRegistered.insert(pwalletIn);
    }
}

void UnregisterWallet(CWallet* pwalletIn)
{
    {
        LOCK(cs_setpwalletRegistered);
        setpwalletRegistered.erase(pwalletIn);
    }
}

// get the wallet transaction with the given hash (if it exists)
bool static GetTransaction(const uint256& hashTx, CWalletTx& wtx)
{
    BOOST_FOREACH(CWallet* pwallet, setpwalletRegistered)
        if (pwallet->GetTransaction(hashTx, wtx))
            return true;
    return false;
}

// erases transaction with the given hash from all wallets
void static EraseFromWallets(uint256 hash)
{
    BOOST_FOREACH(CWallet* pwallet, setpwalletRegistered)
        pwallet->EraseFromWallet(hash);
}

// make sure all wallets know about the given transaction, in the given block
void SyncWithWallets(const CTransaction& tx, const CBlock* pblock, bool fUpdate, bool fConnect)
{
    if (!fConnect)
    {
        // ppcoin: wallets need to refund inputs when disconnecting coinstake
        if (tx.IsCoinStake())
        {
            BOOST_FOREACH(CWallet* pwallet, setpwalletRegistered)
                if (pwallet->IsFromMe(tx))
                    pwallet->DisableTransaction(tx);
        }
        return;
    }

    BOOST_FOREACH(CWallet* pwallet, setpwalletRegistered)
        pwallet->AddToWalletIfInvolvingMe(tx, pblock, fUpdate);
}

// notify wallets about a new best chain
void static SetBestChain(const CBlockLocator& loc)
{
    BOOST_FOREACH(CWallet* pwallet, setpwalletRegistered)
        pwallet->SetBestChain(loc);
}

// notify wallets about an updated transaction
void static UpdatedTransaction(const uint256& hashTx)
{
    BOOST_FOREACH(CWallet* pwallet, setpwalletRegistered)
        pwallet->UpdatedTransaction(hashTx);
}

// dump all wallets
void static PrintWallets(const CBlock& block)
{
    BOOST_FOREACH(CWallet* pwallet, setpwalletRegistered)
        pwallet->PrintWallet(block);
}

// notify wallets about an incoming inventory (for request counts)
void static Inventory(const uint256& hash)
{
    BOOST_FOREACH(CWallet* pwallet, setpwalletRegistered)
        pwallet->Inventory(hash);
}

// ask wallets to resend their transactions
void ResendWalletTransactions()
{
    BOOST_FOREACH(CWallet* pwallet, setpwalletRegistered)
        pwallet->ResendWalletTransactions();
}



//////////////////////////////////////////////////////////////////////////////
//
// Registry Snapshots
//

void GetRegistrySnapshot(CTxDB &txdb, int nReplay, QPRegistry *pregistryTemp)
{
    // find a snapshot earlier than pindexReplay
    int nSnap = nReplay - (nReplay % BLOCKS_PER_SNAPSHOT);
    bool fReadSnapshot = false;
    while (nSnap >= GetPurchaseStart())
    {
        // Older snapshots are pruned, so most heights have none: check
        // before reading, which would log an error for each missing one.
        if (txdb.RegistrySnapshotIsViable(nSnap) &&
            pregistryTemp->ReadSnapshot(txdb, nSnap))
        {
            fReadSnapshot = true;
            break;
        }
        nSnap -= BLOCKS_PER_SNAPSHOT;
    }
    if (!fReadSnapshot)
    {
        // ensure it is fresh
        pregistryTemp->SetNull();
    }
}

// This function finds the first snapshot (which is necessarily
//    in the main chain) earlier than pmemIndexRewindTo.
//    It then sets the registry state to this snapshot, then
//    replays the registry to pmemIndexReplayTo. It also sets
//    pmemIndexForkRet to the highest mainchain block between
//    the snapshot and pmemIndexRewindTo. It sets pmemIndexCurrentRet
//    to latest block replayed. Upon return, pmemIndexCurrentRet
//    should be the same as pmemIndexReplayTo.
bool RewindRegistry(CTxDB &txdb,
                    QPRegistry *pregistry,
                    CBlockMemIndex *pmemIndexRewindTo,
                    CBlockMemIndex *pmemIndexReplayTo,
                    const int nSnapshotType,
                    CBlockMemIndex* &pmemIndexForkRet,
                    CBlockMemIndex* &pmemIndexCurrentRet)
{
    pmemIndexForkRet = NULL;

    int nRewindToHeight = GetMemIndexHeight("RewindRegistry",
                                            pmemIndexRewindTo,
                                            &txdb);

    if (GetFork(nRewindToHeight) < XST_FORKPURCHASE)
    {
        pregistry->SetNull();
        return true;
    }

    if (!pmemIndexRewindTo->pprev)
    {
        // this should never happen
        printf("RewindRegistry(): TSNH no prev block to %s\n"
               "    can't replay registry to Rewind block\n",
               pmemIndexRewindTo->GetBlockHash().ToString().c_str());
        return false;
    }

    // this complicated loop finds the earliest snapshot that is a
    // predecessor to pmemIndexRewindTo
    CBlockMemIndex *pmemIndexSnap = pmemIndexRewindTo;
    int nSnapHeight = nRewindToHeight;
    unsigned int nReadSnapCount = 0;
    while (true)
    {
        if (fDebugQPoS && (nReadSnapCount % 1000 == 0) && (nReadSnapCount > 0))
        {
                printf("RewindRegistry(): Read %u snaps.\n", nReadSnapCount);
        }
        bool fSnapIsPrepurchase = false;
        while (pmemIndexSnap->pprev)
        {
            if (!pmemIndexForkRet)
            {
                if (pmemIndexSnap->IsInMainChain())
                {
                    pmemIndexForkRet = pmemIndexSnap;
                }
            }
            pmemIndexSnap = pmemIndexSnap->pprev;
            nSnapHeight -= 1;
            if (GetFork(nSnapHeight) < XST_FORKPURCHASE)
            {
                fSnapIsPrepurchase = true;
                break;
            }
            if ((nSnapHeight % BLOCKS_PER_SNAPSHOT == 0) &&
                pmemIndexForkRet)
            {
                break;
            }
        }

        if (fSnapIsPrepurchase)
        {
            pregistry->SetNull();
            break;
        }

        if (!pmemIndexSnap->pprev)
        {
            // this should never happen
            printf("RewindRegistry(): TSNH no prev block to %s\n"
                   "    can't replay registry to Snap block\n",
                   pmemIndexSnap->GetBlockHash().ToString().c_str());
            return false;
        }

        // Older snapshots are pruned (only every PERMANENT_SNAPSHOT_RATIO-th
        // is kept), so skip heights without one instead of logging an error
        // for each, e.g. when checking a side branch that forked long ago.
        if (!txdb.RegistrySnapshotIsViable(nSnapHeight))
        {
            continue;
        }
        nReadSnapCount += 1;
        if (pregistry->ReadSnapshot(txdb, nSnapHeight))
        {
            // 1. we need to actually replay the previous block
            // 2. ensure the registry matches the index we backtracked to
            if ((pregistry->GetBlockHeight() != nRewindToHeight) &&
                (pregistry->GetBlockHash() == pmemIndexSnap->GetBlockHash()))
            {
                break;
            }
        }
    }

    int nReplayToHeight = GetMemIndexHeight("RewindRegistry",
                                            pmemIndexReplayTo,
                                            &txdb);

    uint256 hashRegistry = pregistry->GetBlockHash();
    int nHeightRegistry = pregistry->GetBlockHeight();
    printf("RewindRegistry(): replay registry\n"
           "    from %s (%d)\n    to %s (%d)\n",
           hashRegistry.ToString().c_str(),
           nHeightRegistry,
           pmemIndexReplayTo->GetBlockHash().ToString().c_str(),
           nReplayToHeight);

    pmemIndexCurrentRet = mapBlockIndex[hashRegistry];


    if (!pmemIndexReplayTo->pprev)
    {
        // this should never happen
        printf("RewindRegistry(): TSNH no prev block to %s\n"
               "    can't replay registry to Replay block\n",
               pmemIndexReplayTo->GetBlockHash().ToString().c_str());
        return false;
    }

    vector<CBlockMemIndex*> vreplay;  // organized top to bottom
    vreplay.push_back(pmemIndexReplayTo);
    CBlockMemIndex *pmemIndexReplay = pmemIndexReplayTo->pprev;
    int nReplayHeight = nReplayToHeight - 1;
    while (pmemIndexReplay->GetBlockHash() != hashRegistry)
    {
        if (GetFork(nReplayHeight) < XST_FORKPURCHASE)
        {
            // no need to replay blocks preceeding use of registry
            break;
        }
        uint256 hashReplay = pmemIndexReplay->GetBlockHash();
        if (!mapBlockIndex.count(hashReplay))
        {
            // this should happen exceedingly rarely if at all
            printf("RewindRegistry(): TSNH no block %s, can't replay registry\n",
                   hashReplay.ToString().c_str());
            return false;
        }
        if (!pmemIndexReplay->pprev)
        {
            // this should rarely happen, and exceedingly so, if at all
            printf("RewindRegistry(): TSRH no prev block to %s, can't replay registry\n",
                   hashReplay.ToString().c_str());
            return false;
        }
        vreplay.push_back(pmemIndexReplay);
        pmemIndexReplay = pmemIndexReplay->pprev;
        nReplayHeight -= 1;
    }


    int nHeightGot = GetMemIndexHeight("RewindRegistry",
                                       pmemIndexReplay,
                                       &txdb);

    if (nReplayHeight != nHeightGot)
    {
        // This should never happen: stepping back through pprevs
        // arrived at a different height than decrementing height directly.
        printf(("RewindRegistry(): TSNH pprev chain not contiguous\n"
                "  Expected:%d, Got:%d for\n    %s\n"),
               nReplayHeight,
               nHeightGot,
               pmemIndexReplayTo->GetBlockHash().ToString().c_str());
        return false;
    }

    vector<CBlockMemIndex*>::reverse_iterator rit;
    for (rit = vreplay.rbegin(); rit != vreplay.rend(); ++rit)
    {
        CBlockMemIndex *pmemIndex = *rit;
        CDiskBlockIndex diskIndex;
        ReadDiskBlockIndex("RewindRegistry", pmemIndex, diskIndex, &txdb);

        // This may be a side branch, so bad ops must not end the process.
        if (!pregistry->UpdateOnNewBlock(&diskIndex,
                                         nSnapshotType,
                                         fDebugQPoS,
                                         true))
        {
            // this should rarely happen, if at all
            printf("RewindRegistry(): TSRH couldn't update on %s, can't replay registry\n",
                   pmemIndex->GetBlockHash().ToString().c_str());
            return false;
        }
        pmemIndexCurrentRet = pmemIndex;
    }

    printf("RewindRegistry(): Replay done\n    from %s\n    to %s\n",
           hashRegistry.ToString().c_str(),
           pmemIndexReplayTo->GetBlockHash().ToString().c_str());

    return true;
}


//////////////////////////////////////////////////////////////////////////////
//
// mapOrphanTransactions
//

bool AddOrphanTx(const CDataStream& vMsg)
{
    CTransaction tx;
    CDataStream(vMsg) >> tx;
    uint256 hash = tx.GetHash();
    if (mapOrphanTransactions.count(hash))
        return false;

    CDataStream* pvMsg = new CDataStream(vMsg);

    // Ignore big transactions, to avoid a
    // send-big-orphans memory exhaustion attack. If a peer has a legitimate
    // large transaction with a missing parent then we assume
    // it will rebroadcast it later, after the parent transaction(s)
    // have been mined or received.
    // 10,000 orphans, each of which is at most 5,000 bytes big is
    // at most 500 megabytes of orphans:
    if (pvMsg->size() > 5000)
    {
        printf("ignoring large orphan tx (size: %" PRIszu ", hash: %s)\n", pvMsg->size(), hash.ToString().c_str());
        delete pvMsg;
        return false;
    }

    mapOrphanTransactions[hash] = pvMsg;
    BOOST_FOREACH(const CTxIn& txin, tx.vin)
        mapOrphanTransactionsByPrev[txin.prevout.hash].insert(make_pair(hash, pvMsg));

    printf("stored orphan tx %s (mapsz %" PRIszu ")\n", hash.ToString().c_str(),
        mapOrphanTransactions.size());
    return true;
}

void static EraseOrphanTx(uint256 hash)
{
    if (!mapOrphanTransactions.count(hash))
        return;
    const CDataStream* pvMsg = mapOrphanTransactions[hash];
    CTransaction tx;
    CDataStream(*pvMsg) >> tx;
    BOOST_FOREACH(const CTxIn& txin, tx.vin)
    {
        mapOrphanTransactionsByPrev[txin.prevout.hash].erase(hash);
        if (mapOrphanTransactionsByPrev[txin.prevout.hash].empty())
            mapOrphanTransactionsByPrev.erase(txin.prevout.hash);
    }
    delete pvMsg;
    mapOrphanTransactions.erase(hash);
}

unsigned int LimitOrphanTxSize(unsigned int nMaxOrphans)
{
    unsigned int nEvicted = 0;
    while (mapOrphanTransactions.size() > nMaxOrphans)
    {
        // Evict a random orphan:
        uint256 randomhash = GetRandHash();
        map<uint256, CDataStream*>::iterator it = mapOrphanTransactions.lower_bound(randomhash);
        if (it == mapOrphanTransactions.end())
            it = mapOrphanTransactions.begin();
        EraseOrphanTx(it->first);
        ++nEvicted;
    }
    return nEvicted;
}


//////////////////////////////////////////////////////////////////////////////
//
// Inputs
//

const CTxOut& GetOutputFor(const CTxIn& input, const MapPrevTx& inputs)
{
    MapPrevTx::const_iterator mi = inputs.find(input.prevout.hash);
    if (mi == inputs.end())
        throw runtime_error("CTransaction::GetOutputFor() : prevout.hash not found");

    const CTransaction& txPrev = (mi->second).second;
    if (input.prevout.n >= txPrev.vout.size())
        throw runtime_error("CTransaction::GetOutputFor() : prevout.n out of range");

    return txPrev.vout[input.prevout.n];
}



//////////////////////////////////////////////////////////////////////////////
//
// Outputs
//

int64_t GetMinOutputAmount(int nHeight)
{
    if (nHeight < 0)
    {
        return 0;
    }
    int nFork = GetFork(nHeight);
    if (nFork < XST_FORKPURCHASE)
    {
        return 0;
    }
    else if (nTestNet && (nFork < XST_FORKMISSFIX))
    {
        return 0;
    }
    else
    {
        return chainParams.MIN_TXOUT_AMOUNT;
    }
}

//////////////////////////////////////////////////////////////////////////////
//
// CTransaction and CTxIndex
//

// True if the transaction is in a block of the main chain. This depends on
// which block this node is at. Always true before the rule applies.
static bool IsSignatoryInputConfirmed(const uint256& hashTx)
{
    if (GetFork(pindexBest->nHeight) < XST_FORKQPOSB)
    {
        return true;
    }
    CTransaction tx;
    uint256 hashBlock = 0;
    unsigned int nTimeBlock;
    if (!GetTransaction(hashTx, tx, hashBlock, nTimeBlock))
    {
        // input transaction unknown
        return false;
    }
    if (hashBlock == 0)
    {
        // block of input transaction unknown
        return false;
    }
    CMapBlockIndex::iterator mi = mapBlockIndex.find(hashBlock);
    if ((mi == mapBlockIndex.end()) || !(*mi).second)
    {
        // block containing input transaction not in block index
        return false;
    }
    return (*mi).second->IsInMainChain();
}

// empty keyRet on return means the input may be good, but can't get key
// can only get signatory (compressed pubkey) from PUBKEY/HASH and CLAIM
bool CTransaction::GetSignatory(const MapPrevTx &mapInputs,
                                unsigned int idx, CPubKey &keyRet) const
{
    keyRet.Clear();
    txnouttype typetxo;
    vector<valtype> vSolutions;
    if (idx >= vin.size())
    {
        return false;
    }

    CTxIn input = vin[idx];

    // the input should be in the main chain so that the registry isn't
    // changed, leaving the input with an obsolete signatory
    if (!IsSignatoryInputConfirmed(input.prevout.hash))
    {
        return false;
    }

    CTxOut prevout = GetOutputFor(input, mapInputs);
    if (!Solver(prevout.scriptPubKey, typetxo, vSolutions))
    {
        // input is bad
        return false;
    }
    switch (typetxo)
    {
        case TX_PUBKEY:
            keyRet = CPubKey(vSolutions.front());
            if (!keyRet.IsCompressed())
            {
                // pubkey is fine, but only compressed pubkeys are allowed
                return false;
            }
            break;
        case TX_PUBKEYHASH:
        case TX_CLAIM:
            // extract pubkey from scriptSig (last 33 bytes)
            //     scriptSig: <sig> <pubKey>
            // sig validation of inputs done elsewhere since this is a spend
            if (input.scriptSig.size() >= 33)
            {
                CScript::const_iterator last = input.scriptSig.end();
                CScript::const_iterator first = last - 33;
                keyRet = CPubKey(static_cast<valtype>(CScript(first, last)));
            }
            else
            {
                return false;
            }
            break;
        default:
            return false;
    }
    return true;
}


// compares keys to the input signatory
bool CTransaction::ValidateSignatory(const MapPrevTx &mapInputs,
                                     int idx, CPubKey &key) const
{
    CPubKey keySignatory;
    if (!GetSignatory(mapInputs, 0, keySignatory))
    {
        // nonstandard
        return false;
    }
    if (keySignatory.IsEmpty())
    {
        // set key input should be PUBKEY, PUBKEYHASH, or CLAIM
        return false;
    }
    return (keySignatory == key);
}

// compares vKeys to the input signatory
bool CTransaction::ValidateSignatory(const MapPrevTx &mapInputs,
                                     int idx, vector<CPubKey> &vKeys) const
{
    CPubKey keySignatory;
    if (!GetSignatory(mapInputs, 0, keySignatory))
    {
        // nonstandard
        return false;
    }
    if (keySignatory.IsEmpty())
    {
        // set key input should be PUBKEY, PUBKEYHASH, or CLAIM
        return false;
    }
    bool fValid = false;
    vector<CPubKey>::const_iterator it;
    for (it = vKeys.begin(); it != vKeys.end(); ++it)
    {
        if (keySignatory == *it)
        {
            fValid = true;
            break;
        }
    }
    return fValid;
}

// compares owner key of nStakerID to the input signatory
bool CTransaction::ValidateSignatory(const QPRegistry *pregistry,
                                     const MapPrevTx &mapInputs,
                                     int idx, unsigned int nStakerID,
                                     QPKeyType fKeyTypes) const
{
    vector<CPubKey> vKeys;
    if (fKeyTypes & QPKEY_OWNER)
    {
        CPubKey key;
        if (!pregistry->GetOwnerKey(nStakerID, key))
        {
            // ID doesn't correspond to a qualified staker
            return false;
        }
        vKeys.push_back(key);
    }
    if (fKeyTypes & QPKEY_MANAGER)
    {
        CPubKey key;
        if (!pregistry->GetManagerKey(nStakerID, key))
        {
            // ID doesn't correspond to a qualified staker
            return false;
        }
        vKeys.push_back(key);
    }
    if (fKeyTypes & QPKEY_DELEGATE)
    {
        CPubKey key;
        if (!pregistry->GetDelegateKey(nStakerID, key))
        {
            // ID doesn't correspond to a qualified staker
            return false;
        }
        vKeys.push_back(key);
    }
    if (fKeyTypes & QPKEY_CONTROLLER)
    {
        CPubKey key;
        if (!pregistry->GetControllerKey(nStakerID, key))
        {
            // ID doesn't correspond to a qualified staker
            return false;
        }
        vKeys.push_back(key);
    }
    return ValidateSignatory(mapInputs, idx, vKeys);
}

// this does a full check: depends on the state of the registry
// total value in and out is checked elsewhere, where it is more sensible
// mapRet is keyed by the normalized (lowercase) alias
bool CTransaction::CheckPurchases(const QPRegistry *pregistry,
                                  int64_t nStakerPrice,
                                  map<string, qpos_purchase> &mapRet) const
{
    int nFork = GetFork(nBestHeight + 1);
    BOOST_FOREACH(const CTxOut &txout, vout)
    {
        txnouttype typetxo;
        vector<valtype> vSolutions;
        if (!Solver(txout.scriptPubKey, typetxo, vSolutions))
        {
            // nonstandard
            return false;
        }
        if ((typetxo != TX_PURCHASE1) && (typetxo != TX_PURCHASE4))
        {
            // not a purchase
            continue;
        }
        if (nFork < XST_FORKPURCHASE)
        {
            // too soon to purchase
            // No DoS: this node may simply be behind.
            return error("CheckPurchase() : too soon");
        }
        if (txout.nValue != 0)
        {
            // purchase output can't have a value
            return DoS(100, error("CheckPurchase() : has value"));
        }
        if (vSolutions.empty())
        {
            // this should never happen (going to dos anyway just in case)
            return DoS(100, error("CheckPurchase() : TSNH no vSolution"));
        }
        valtype vch = vSolutions.front();
        qpos_purchase purchase;
        ExtractPurchase(vch, purchase);
        if (typetxo == TX_PURCHASE1)
        {
            if (purchase.keys.size() != 1)
            {
                // malformed PURCHASE1
                return DoS(100, error("CheckPurchase() : malformed 1"));
            }
        }
        else if (purchase.keys.size() < 3 || purchase.keys.size() > 4)
        {
            // malformed PURCHASE4
            return DoS(100, error("CheckPurchase() : malformed 4"));
        }
        // The price and the available names and NFTs depend on which block
        // this node is at, so two honest nodes a block apart can disagree.
        // Refuse the purchase, but don't hold it against the sender.
        // disallowing more than 2x price removes any chance of overflow
        if (purchase.value < nStakerPrice)
        {
            // too little paid for registration
            return error("CheckPurchase() : too little paid");
        }
        if (purchase.value > (nStakerPrice * 2))
        {
            // excessive amount paid for registration
            return error("CheckPurchase() : too much paid");
        }
        if (purchase.pcm > 100000)
        {
            // can't delegate more than 100%
            return DoS(100, error("CheckPurchase() : too much delegate pay"));
        }

        string sLC;
        // user is selecting an NFT by specifying an NFT ID instead of name
        if (purchase.nft > 0)
        {
            if (!pregistry->NftIsAvailable(purchase.nft, sLC))
            {
                if (mapNfts.count(purchase.nft) == 0)
                {
                    return DoS(100, error("CheckPurchase() : no such NFT"));
                }
                // taken, at least as far as this node knows
                return error("CheckPurchase() : NFT unavailable");
            }
            purchase.alias = mapNfts[purchase.nft].strNickname;
        }
        else if (pregistry->AliasIsAvailable(purchase.alias, sLC))
        {
            if (pregistry->GetNftIDForAlias(sLC, purchase.nft))
            {
                string sCharKey;
                if (!pregistry->NftIsAvailable(purchase.nft, sCharKey))
                {
                    return error("CheckPurchase() : NFT unavailable");
                }
                if (sCharKey != sLC)
                {
                    // the lookup map doesn't match the map by id
                    return error("CheckPurchase(): TSNH NFT mismatch");
                }
                purchase.alias = mapNfts[purchase.nft].strNickname;
            }
        }
        else
        {
            // alias is not valid or is taken (should have checked)
            if (!AliasIsValid(purchase.alias))
            {
                return DoS(100, error("CheckPurchase() : invalid alias"));
            }
            return error("CheckPurchase() : alias unavailable");
        }

        if (mapRet.count(sLC) > 0)
        {
            // tx registers same alias more than once
            return DoS(100, error("CheckPurchase() : multiple regs"));
        }
        mapRet[sLC] = purchase;
    }
    // returns true for no registrations too
    // to know if any were registered, check size of mapRet
    return true;
}


// this does a full check: depends on the state of the registry
// lots of checks are done to allow 1, 2, 3, or 4 key changes in one tx
// enforces that owner change is last, if there are multiple changes
// vout order determines sequence of key changes
// return pair is <staker ID, vector of setkeys>
// Whether a staker is qualified, and which keys it has, depends on which block
// this node is at, so two honest nodes a block apart can disagree. Failing
// those checks is not held against the sender (no DoS).
bool CTransaction::CheckSetKeys(const QPRegistry *pregistry,
                                const MapPrevTx &mapInputs,
                                vector<qpos_setkey> &vRet) const
{
    // one block after the purchase period starts
    int nFork = GetFork(nBestHeight);
    vRet.clear();
    int fKeyTypes = 0;
    unsigned int nStakerID = 0;
    BOOST_FOREACH(const CTxOut &txout, vout)
    {
        txnouttype typetxo;
        vector<valtype> vSolutions;
        if (!Solver(txout.scriptPubKey, typetxo, vSolutions))
        {
            printf("CheckSetKeys(): fail: nonstandard\n");
            // nonstandard
            return false;
        }
        if ((typetxo != TX_SETOWNER) &&
            (typetxo != TX_SETMANAGER) &&
            (typetxo != TX_SETDELEGATE) &&
            (typetxo != TX_SETCONTROLLER))
        {
            continue;
        }
        // one block after the purchase period starts
        if (nFork < XST_FORKPURCHASE)
        {
            // too soon to setkeys
            return error("CheckSetKeys() : too soon");
        }
        if (txout.nValue != 0)
        {
            // setkey output can't have a value
            return DoS(100, error("CheckSetKeys() : has value"));
        }
        if (vin.size() != 1)
        {
            // key setting transactions have only 1 input
            // to avoid complex searches through inputs for keys
            return DoS(100, error("CheckSetKeys() : multiple inputs"));
        }
        QPKeyType fThisKeyType = mapQPoSKeyTypes[typetxo];
        if (fKeyTypes & fThisKeyType)
        {
            return DoS(100, error("CheckSetKeys() : multiple assignment"));
        }
        if ((fThisKeyType != QPKEY_OWNER) && (QPKEY_OWNER & fKeyTypes))
        {
            // can't change owner then expect any other key change to work
            // especially since registry won't be updated until the
            //    tx is connected
            return DoS(100, error("CheckSetKeys() : owner already changed"));
        }
        if (((fThisKeyType != QPKEY_MANAGER) &&
             (fThisKeyType != QPKEY_OWNER)) &&
            (QPKEY_MANAGER & fKeyTypes))
        {
            // force manager change to come after other key type changes
            //    except owner, in case the signatory is manager
            // will not go through the complexities of investigating signatory
            //    here just to allow more flexible ordering
            return DoS(100, error("CheckSetKeys() : manager already changed"));
        }
        qpos_setkey setkey;
        setkey.keytype = fThisKeyType;
        ExtractSetKey(vSolutions.front(), setkey);
        if ((fThisKeyType == QPKEY_DELEGATE) && (setkey.pcm > 100000))
        {
            return DoS(100, error("CheckSetKeys() : pcm too high"));
        }
        if (nStakerID == 0)
        {
            if (!pregistry->IsQualifiedStaker(setkey.id))
            {
                // disqualified stakers get purged before key
                // changes would have any effect
                return error("CheckSetKeys() : disqualified");
            }
            nStakerID = setkey.id;
        }
        else if (setkey.id != nStakerID)
        {
            // avoid complexities by disallowing more than one ID
            return DoS(100, error("CheckSetKeys() : changing multiple IDs"));
        }
        vRet.push_back(setkey);
        fKeyTypes |= fThisKeyType;
    }
    if (!fKeyTypes)
    {
        printf("CheckSetKeys(): fail: no setkeys`\n");
        return false;
    }
    if (QPKEY_OWNER & fKeyTypes)
    {
        // only owner can change owner
        if (!ValidateSignatory(pregistry, mapInputs, 0, nStakerID, QPKEY_OWNER))
        {
            // signatory doesn't own staker
            return error("CheckSetKeys() : sig not owner");
        }
    }
    else
    {
        // manager can change everything but owner, including manager
        if (!ValidateSignatory(pregistry, mapInputs, 0, nStakerID, QPKEY_OM))
        {
            // signatory isn't staker or manager
            return error("CheckSetKeys() : sig not owner or manager");
        }
    }
    return true;
}

// this does a full check: depends on the state of the registry
// only one state change per tx allowed because only one ID is allowed per tx
// true return value and setstateRet.id == 0 may be a good tx, but not setstate
// Whether a staker is qualified, and which keys it has, depends on which block
// this node is at, so two honest nodes a block apart can disagree. Failing
// those checks is not held against the sender (no DoS).
bool CTransaction::CheckSetState(const QPRegistry *pregistry,
                                 const MapPrevTx &mapInputs,
                                 qpos_setstate &setstateRet) const
{
    // one block after the purchase period starts
    int nFork = GetFork(nBestHeight);
    qpos_setstate setstate;
    setstate.id = 0;
    setstate.enable = false;
    txnouttype typetxo;
    vector<valtype> vSolutions;
    for (unsigned int i = 0; i < vout.size(); ++i)
    {
        if (!Solver(vout[i].scriptPubKey, typetxo, vSolutions))
        {
            // nonstandard
            printf("CheckSetState(): nonstandard\n");
            return false;
        }
        if ((typetxo != TX_ENABLE) && (typetxo != TX_DISABLE))
        {
            continue;
        }
        // one block after the purchase period starts
        if (nFork < XST_FORKPURCHASE)
        {
            // too soon to set state
            return error("CheckSetState() : too soon");
        }
        if (vout[i].nValue != 0)
        {
            // setstate output can't have a value
            return DoS(100, error("CheckSetState() : has value"));
        }
        if (setstate.id != 0)
        {
            // only allow one per tx
            return DoS(100, error("CheckSetState() : multiple setstates"));
        }
        if (vin.size() != 1)
        {
            // avoid searching for keys by allowing only 1 input
            return DoS(100, error("CheckSetState() : multiple inputs"));
        }
        setstate.enable = (typetxo == TX_ENABLE);
        ExtractSetState(vSolutions.front(), setstate);
        if (!pregistry->IsQualifiedStaker(setstate.id))
        {
            // disallow setting state of disqualified stakers even if extant
            return error("CheckSetState() : staker disqualified");
        }
        if (!ValidateSignatory(pregistry, mapInputs, 0, setstate.id, QPKEY_OMC))
        {
            // signatory doesn't own, manage, or control the staker
            return error("CheckSetState() : sig not O/M/C");
        }
    }
    setstateRet.id = setstate.id;
    setstateRet.enable = setstate.enable;
    return true;
}

// this does a full check: depends on the state of the registry
// false return value means claim is malformed or illegal
// The balance and the time of the last claim depend on which block this node is
// at, so failing those checks is not held against the sender (no DoS).
bool CTransaction::CheckClaim(const QPRegistry *pregistry,
                              const MapPrevTx &mapInputs,
                              qpos_claim &claimRet) const
{
    // 0 claim value with return true means tx is okay, but not a claim
    // any false return value means tx or inputs are bad
    claimRet.value = 0;
    bool fFoundClaim = false;
    txnouttype typetxo;
    vector<valtype> vSolutions;
    // this loop is complicated so it doesn't return false
    // for valid non-claim transactions
    for (unsigned int i = 0; i < vout.size(); ++i)
    {
        if (!Solver(vout[i].scriptPubKey, typetxo, vSolutions))
        {
            // claim outputs must match a template (i.e. nonstandard)
            return false;
        }
        // claims can only have 1 input and 1 output to keep things simple
        if (typetxo == TX_CLAIM)
        {
            if (vin.size() != 1)
            {
                return DoS(100, error("CheckClaim() : qty inputs not 1"));
            }
            if (vout.size() != 1)
            {
                return DoS(100, error("CheckClaim() : qty outputs not 1"));
            }
            fFoundClaim = true;
        }
    }
    if (!fFoundClaim)
    {
        // tx could very well be fine, but it isn't a claim
        return true;
    }

    if ((!fTestNet) && (GetFork(nBestHeight - QP_BLOCKS_PER_DAY) < XST_FORKQPOS))
    {
        // too soon to claim
        return error("CheckClaim() : too soon for claim");
    }

    ExtractClaim(vSolutions.front(), claimRet);

    if (claimRet.value < chainParams.MIN_TXOUT_AMOUNT)
    {
        // claim amount is too little for any tx
        return DoS(100, error("CheckClaim() : too little"));
    }

    if (!pregistry->CanClaim(claimRet.key, claimRet.value))
    {
        // account owner (key) cannot claim this amount
        return error("CheckClaim() : illegal amount");
    }

    if (!ValidateSignatory(mapInputs, 0, claimRet.key))
    {
        if (!IsSignatoryInputConfirmed(vin[0].prevout.hash))
        {
            // No DoS: the sender may have the block with the input already.
            return error("CheckClaim() : input not in main chain");
        }
        // signatory doesn't own any registry ledger account
        return DoS(100, error("CheckClaim() : invalid signatory"));
    }

    return true;
}

// this does a full check: depends on the state of the registry
// lots of checks are done to allow setting multiple keys
// does not allow setting the same key twice in a single transaction
// vout order determines sequence of key changes
// return is vector of setmetas
// Whether a staker is qualified, and which keys it has, depends on which block
// this node is at, so two honest nodes a block apart can disagree. Failing
// those checks is not held against the sender (no DoS).
bool CTransaction::CheckSetMetas(const QPRegistry *pregistry,
                                 const MapPrevTx &mapInputs,
                                 vector<qpos_setmeta> &vRet) const
{
    // one block after the purchase period starts
    int nFork = GetFork(nBestHeight);
    vRet.clear();
    unsigned int nStakerID = 0;
    map<string, string> mapMetas;
    bool fCheckedSignatory = false;
    BOOST_FOREACH(const CTxOut &txout, vout)
    {
        txnouttype typetxo;
        vector<valtype> vSolutions;
        if (!Solver(txout.scriptPubKey, typetxo, vSolutions))
        {
            printf("CheckSetMetas(): fail: nonstandard\n");
            // nonstandard
            return false;
        }
        if (typetxo != TX_SETMETA)
        {
            continue;
        }
        // one block after the purchase period starts
        if (nFork < XST_FORKPURCHASE)
        {
            // too soon to setkeys
            return error("CheckSetMetas() : too soon");
        }
        if (txout.nValue != 0)
        {
            // setmeta output can't have a value
            return DoS(100, error("CheckSetMetas() : has value"));
        }
        if (vin.size() != 1)
        {
            // meta setting transactions have only 1 input
            // to avoid complex searches through inputs for keys
            return DoS(100, error("CheckSetMetas() : multiple inputs"));
        }

        qpos_setmeta setmeta;
        ExtractSetMeta(vSolutions.front(), setmeta);
        if (nStakerID == 0)
        {
            if (!pregistry->IsQualifiedStaker(setmeta.id))
            {
                // disqualified stakers get purged before key
                // changes would have any effect
                return error("CheckSetMetas() : not qualified");
            }
            nStakerID = setmeta.id;
        }
        else if (setmeta.id != nStakerID)
        {
            // avoid complexities by disallowing more than one ID
            return DoS(100, error("CheckSetMetas() : multiple stakers"));
        }

        QPKeyType fAuthorities = CheckMetaKey(setmeta.key);
        if (fAuthorities == QPKEY_NONE)
        {
            return DoS(100, error("CheckSetMetas() : key not valid"));
        }

        if (!CheckMetaValue(setmeta.value))
        {
            return DoS(100, error("CheckSetMetas() : value not valid"));
        }

        if (mapMetas.count(setmeta.key))
        {
            // disallow setting the same key twice in the same transaction
            return DoS(100, error("CheckSetMetas() : changing key twice"));
        }

        mapMetas[setmeta.key] = setmeta.value;

        // only need to do this once per tx because only one ID allowed
        if (!fCheckedSignatory)
        {
            if (!ValidateSignatory(pregistry, mapInputs, 0, setmeta.id, fAuthorities))
            {
                // signatory isn't authorized to set meta
                return error("CheckSetMetas() : sig not authorized");
            }
            fCheckedSignatory = true;
        }
        vRet.push_back(setmeta);
    }
    return true;
}

bool CTransaction::CheckQPoS(const QPRegistry *pregistryTemp,
                             const MapPrevTx &mapInputs,
                             unsigned int nTime,
                             const vector<QPTxDetails> &vDeets,
                             const CBlockIndex *pindexPrev,
                             map<string, qpos_purchase> &mapPurchasesRet,
                             map<unsigned int, vector<qpos_setkey> > &mapSetKeysRet,
                             map<CPubKey, vector<qpos_claim> > &mapClaimsRet,
                             map<unsigned int, vector<qpos_setmeta> > &mapSetMetasRet,
                             vector<QPTxDetails> &vDeetsRet) const
{
    int nFork = GetFork(pindexPrev->nHeight + 1);
    bool fPurchasesChecked = false;
    bool fSetKeysChecked = false;
    bool fSetStateChecked = false;
    bool fClaimChecked = false;
    bool fSetMetasChecked = false;
    // validate the candidate qPoS transactions
    BOOST_FOREACH(const QPTxDetails &deet, vDeets)
    {
        switch (static_cast<txnouttype>(deet.t))
        {
        case TX_PURCHASE1:
        case TX_PURCHASE4:
          {
            if (fPurchasesChecked)
            {
                break;
            }
            uint32_t N = static_cast<uint32_t>(
                            pregistryTemp->GetNumberQualified());
            int64_t nStakerPrice = GetStakerPrice(N,
                                                  pindexPrev->nMoneySupply,
                                                  nFork);
            map<string, qpos_purchase> mapTxPrchs;
            if (!CheckPurchases(pregistryTemp, nStakerPrice, mapTxPrchs))
            {
                return error("CheckQPoS(): purchase fail");
            }
            map<string, qpos_purchase>::const_iterator it;
            // two loops because we have to check all first
            // tx must fail if any fail
            for (it = mapTxPrchs.begin(); it != mapTxPrchs.end(); ++it)
            {
                if (mapPurchasesRet.count(it->first))
                {
                    // multiple purchases for name
                    return DoS(100, error("CheckQPoS() : multiple purchases"));
                }
            }
            for (it = mapTxPrchs.begin(); it != mapTxPrchs.end(); ++it)
            {
                mapPurchasesRet[it->first] = it->second;
            }
            fPurchasesChecked = true;
            break;
          }
        case TX_SETOWNER:
        case TX_SETMANAGER:
        case TX_SETDELEGATE:
        case TX_SETCONTROLLER:
          {
            if (fSetKeysChecked)
            {
                break;
            }
            vector<qpos_setkey> vSetKeys;
            if (!CheckSetKeys(pregistryTemp, mapInputs, vSetKeys))
            {
                return error("CheckQPoS(): setkey fail");
            }
            if (vSetKeys.empty())
            {
                // this should never happen (dos anyway just in case)
                return DoS(100, error("CheckQPoS() : TSNH no keys set"));
            }
            if (mapSetKeysRet.count(vSetKeys[0].id))
            {
                return DoS(100, error("CheckQPoS() : multiple setkeys"));
            }
            mapSetKeysRet[vSetKeys[0].id] = vSetKeys;
            fSetKeysChecked = true;
            break;
          }
        case TX_ENABLE:
        case TX_DISABLE:
          {
            if (fSetStateChecked)
            {
                // this should never happen (dos anyway just in case)
                return DoS(100, error("CheckQPoS() : TSNH multiple setstates"));
            }
            qpos_setstate setstate;
            if (!CheckSetState(pregistryTemp, mapInputs, setstate))
            {
                return error("CheckQPoS(): bad setstate");
            }
            fSetStateChecked = true;
            break;
          }
        case TX_CLAIM:
          {
            if (fClaimChecked)
            {
                // this should never happen (dos anyway just in case)
                return DoS(100, error("CheckQPoS() : TSNH multiple claims"));
            }
            qpos_claim claim;
            if (!CheckClaim(pregistryTemp, mapInputs, claim))
            {
                return error("CheckQPoS() : bad claim");
            }
            map<CPubKey, vector<qpos_claim> >::const_iterator it;
            it = mapClaimsRet.find(claim.key);
            if (it != mapClaimsRet.end())
            {
                int64_t nTotal = claim.value;
                BOOST_FOREACH(const qpos_claim &c, it->second)
                {
                    nTotal += c.value;
                }
                if (!pregistryTemp->CanClaim(claim.key, nTotal, nTime))
                {
                    return error("CheckQPoS() : invalid total claimed");
                }
            }
            mapClaimsRet[claim.key].push_back(claim);
            fClaimChecked = true;
            break;
          }
        case TX_SETMETA:
          {
            if (fSetMetasChecked)
            {
                break;
            }
            vector<qpos_setmeta> vSetMetas;
            if (!CheckSetMetas(pregistryTemp, mapInputs, vSetMetas))
            {
                return error("CheckQPoS(): setmeta fail");
            }
            if (vSetMetas.empty())
            {
                // this should never happen (dos anyway just in case)
                return DoS(100, error("CheckQPoS() : no metas set"));
            }
            fSetMetasChecked = true;
            break;
          }
        default:
          {
            // this should never happen
            return DoS(100, error("CheckQPoS() : TSNH unknonwn qPoS op"));
          }
        }
        vDeetsRet.push_back(deet);
    }
    return true;
}


// use only for fully validated transactions, no real checks are performed
// returns true if any of the qPoS transactions need inputs
bool CTransaction::GetQPTxDetails(const uint256& hashBlock,
                                  vector<QPTxDetails> &vDeets) const
{
    uint256 hashTx(GetHash());
    bool fNeedsInputs = false;
    vector<valtype> vSolutions;
    txnouttype whichType;
    for (unsigned int nOut = 0; nOut < vout.size(); ++nOut)
    {
        const CTxOut& txout = vout[nOut];
        if (!Solver(txout.scriptPubKey, whichType, vSolutions))
        {
            continue;
        }
        QPTxDetails deets;
        deets.t = whichType;
        deets.hash = hashBlock;
        deets.txid = hashTx;
        deets.n = nOut;
        switch (whichType)
        {
        case TX_PURCHASE1:
        case TX_PURCHASE4:
            ExtractPurchase(vSolutions.front(), deets);
            break;
        case TX_SETOWNER:
        case TX_SETMANAGER:
        case TX_SETDELEGATE:
        case TX_SETCONTROLLER:
            fNeedsInputs = true;
            ExtractSetKey(vSolutions.front(), deets);
            break;
        case TX_ENABLE:
        case TX_DISABLE:
            fNeedsInputs = true;
            ExtractSetState(vSolutions.front(), deets);
            break;
        case TX_CLAIM:
            fNeedsInputs = true;
            ExtractClaim(vSolutions.front(), deets);
            break;
        case TX_SETMETA:
            fNeedsInputs = true;
            ExtractSetMeta(vSolutions.front(), deets);
            break;
        default:
            continue;
        }
        vDeets.push_back(deets);
    }
    return fNeedsInputs;
}

// returns true if any of the outputs are feework
bool CTransaction::HasFeework() const
{
    vector<valtype> vSolutions;
    txnouttype whichType;
    for (unsigned int nOut = 0; nOut < vout.size(); ++nOut)
    {
        const CTxOut& txout = vout[nOut];
        if (!Solver(txout.scriptPubKey, whichType, vSolutions))
        {
            continue;
        }
        if (whichType == TX_FEEWORK)
        {
            return true;
        }
    }
    return false;
}

bool CTransaction::ReadFromDisk(CTxDB& txdb, COutPoint prevout, CTxIndex& txindexRet)
{
    SetNull();
    if (!txdb.ReadTxIndex(prevout.hash, txindexRet))
    {
        return false;
    }
    if (!ReadFromDisk(txindexRet.pos))
        return false;
    if (prevout.n >= vout.size())
    {
        SetNull();
        return false;
    }
    return true;
}

bool CTransaction::ReadFromDisk(CTxDB& txdb, COutPoint prevout)
{
    CTxIndex txindex;
    return ReadFromDisk(txdb, prevout, txindex);
}

bool CTransaction::ReadFromDisk(COutPoint prevout)
{
    CTxDB txdb("r");
    CTxIndex txindex;
    return ReadFromDisk(txdb, prevout, txindex);
}

bool CTransaction::IsQPoSTx() const
{
    for (unsigned int i = 0; i < vout.size(); ++i)
    {
        txnouttype typetxo;
        vector<valtype> vSolutions;
        Solver(vout[i].scriptPubKey, typetxo, vSolutions);
        switch (typetxo)
        {
            case TX_PURCHASE1:
            case TX_PURCHASE4:
            case TX_SETOWNER:
            case TX_SETMANAGER:
            case TX_SETDELEGATE:
            case TX_SETCONTROLLER:
            case TX_ENABLE:
            case TX_DISABLE:
            case TX_CLAIM:
            case TX_SETMETA:
                return true;
            default:
                continue;
        }
    }
    return false;
}

bool CTransaction::IsStandard(int nNewHeight) const
{
    if (nVersion > CTransaction::CURRENT_VERSION)
    {
        return false;
    }

    int nFork = GetFork(nNewHeight);

    if (nFork >= XST_FORK005)
    {
        if (vout.size() < 1)
        {
             return false;
        }

        // Treat non-final transactions as non-standard to prevent a specific type
        // of double-spend attack, as well as DoS attacks. (if the transaction
        // can't be mined, the attacker isn't expending resources broadcasting it)
        // Basically we don't want to propagate transactions that can't be included in
        // the next block.
        //
        // However, IsFinalTx() is confusing... Without arguments, it uses
        // chainActive.Height() to evaluate nLockTime; when a block is
        // accepted, chainActive.Height()
        // is set to the value of nHeight in the block. However, when IsFinalTx()
        // is called within CBlock::AcceptBlock(), the height of the block *being*
        // evaluated is what is used. Thus if we want to know if a transaction can
        // be part of the *next* block, we need to call IsFinalTx() with one more
        // than chainActive.Height().
        //
        // Timestamps on the other hand don't get any special treatment, because we
        // can't know what timestamp the next block will have, and there aren't
        // timestamp applications where it matters.
        if (!IsFinal(nNewHeight))
        {
            return false;
        }

        // nTime, aka GetTxTime(), has a different purpose from nLockTime
        // but can be used in similar attacks
        // CTransaction gets timestamp from block upon NOTXTIME_VERSION
        // block timestamp checked elsewhere
        if (HasTimestamp() && (GetTxTime() > FutureDrift(GetAdjustedTime())))
        {
            return false;
        }

        // Extremely large transactions with lots of inputs can cost the network
        // almost as much to process as they cost the sender in fees, because
        // computing signature hashes is O(ninputs*txsize). Limiting transactions
        // to MAX_STANDARD_TX_SIZE mitigates CPU exhaustion attacks.
        unsigned int sz = GetSerializeSize(SER_NETWORK, CTransaction::CURRENT_VERSION);
        if (sz >= chainParams.MAX_STANDARD_TX_SIZE)
        {
            return false;
        }
    }

    BOOST_FOREACH(const CTxIn& txin, vin)
    {
        // Biggest 'standard' txin is a 3-signature 3-of-3 CHECKMULTISIG
        // pay-to-script-hash, which is 3 ~80-byte signatures, 3
        // ~65-byte public keys, plus a few script ops.
        if (txin.scriptSig.size() > 500)
        {
            return false;
        }
        if (!txin.scriptSig.IsPushOnly())
        {
            return false;
        }
    }

    unsigned int nDataOut = 0;
    unsigned int nTxnOut = 0;
    txnouttype whichType;
    BOOST_FOREACH(const CTxOut& txout, vout)
    {
        if (!::IsStandard(txout.scriptPubKey, whichType))
        {
            return false;
        }
        if (whichType == TX_NULL_DATA)
        {
            nDataOut++;
        }
        else
        {
            if ((txout.nValue == 0) && (nFork < XST_FORKPURCHASE2))
            {
                return false;
            }
            nTxnOut++;
        }
    }
    if (nDataOut > nTxnOut)
    {
        return false;
    }
    return true;
}

//
// Check transaction inputs, and make sure any
// pay-to-script-hash transactions are evaluating IsStandard scripts
//
// Why bother? To avoid denial-of-service attacks; an attacker
// can submit a standard HASH... OP_EQUAL transaction,
// which will get accepted into blocks. The redemption
// script can be anything; an attacker could use a very
// expensive-to-check-upon-redemption script like:
//   DUP CHECKSIG DROP ... repeated 100 times... OP_1
//
bool CTransaction::AreInputsStandard(const MapPrevTx& mapInputs) const
{
    if (IsCoinBase())
        return true; // Coinbases don't use vin normally

    for (unsigned int i = 0; i < vin.size(); i++)
    {
        const CTxOut& prev = GetOutputFor(vin[i], mapInputs);

        vector<vector<unsigned char> > vSolutions;
        txnouttype whichType;
        // get the scriptPubKey corresponding to this input:
        const CScript& prevScript = prev.scriptPubKey;
        if (!Solver(prevScript, whichType, vSolutions))
            return false;
        int nArgsExpected = ScriptSigArgsExpected(whichType, vSolutions);
        if (nArgsExpected < 0)
            return false;

        // Transactions with extra stuff in their scriptSigs are
        // non-standard. Note that this EvalScript() call will
        // be quick, because if there are any operations
        // beside "push data" in the scriptSig the
        // IsStandard() call returns false
        vector<vector<unsigned char> > stack;
        if (!EvalScript(stack, vin[i].scriptSig, *this, i, SCRIPT_VERIFY_NONE, 0))
            return false;

        if (whichType == TX_SCRIPTHASH)
        {
            if (stack.empty())
                return false;
            CScript subscript(stack.back().begin(), stack.back().end());
            vector<vector<unsigned char> > vSolutions2;
            txnouttype whichType2;
            if (!Solver(subscript, whichType2, vSolutions2))
                return false;
            if (whichType2 == TX_SCRIPTHASH)
                return false;

            int tmpExpected;
            tmpExpected = ScriptSigArgsExpected(whichType2, vSolutions2);
            if (tmpExpected < 0)
                return false;
            nArgsExpected += tmpExpected;
        }

        if (stack.size() != (unsigned int)nArgsExpected)
            return false;
    }

    return true;
}

unsigned int
CTransaction::GetLegacySigOpCount() const
{
    unsigned int nSigOps = 0;
    BOOST_FOREACH(const CTxIn& txin, vin)
    {
        nSigOps += txin.scriptSig.GetSigOpCount(false);
    }
    BOOST_FOREACH(const CTxOut& txout, vout)
    {
        nSigOps += txout.scriptPubKey.GetSigOpCount(false);
    }
    return nSigOps;
}


int CMerkleTx::SetMerkleBranch(const CBlock* pblock)
{
    if (fClient)
    {
        if (hashBlock == 0)
            return 0;
    }
    else
    {
        CBlock blockTmp;
        if (pblock == NULL)
        {
            // Load the block this tx is in
            CTxIndex txindex;
            if (!CTxDB("r").ReadTxIndex(GetHash(), txindex))
                return 0;
            if (!blockTmp.ReadFromDisk(txindex.pos.nFile, txindex.pos.nBlockPos))
                return 0;
            pblock = &blockTmp;
        }

        // Update the tx's hashBlock
        hashBlock = pblock->GetHash();

        // Locate the transaction
        for (nIndex = 0; nIndex < (int)pblock->vtx.size(); nIndex++)
            if (pblock->vtx[nIndex] == *(CTransaction*)this)
                break;
        if (nIndex == (int)pblock->vtx.size())
        {
            vMerkleBranch.clear();
            nIndex = -1;
            printf("ERROR: SetMerkleBranch() : couldn't find tx in block\n");
            return 0;
        }

        // Fill in merkle branch
        vMerkleBranch = pblock->GetMerkleBranch(nIndex);
    }

    // Is the tx in a block that's in the main chain
    CMapBlockIndex::iterator mi = mapBlockIndex.find(hashBlock);
    if (mi == mapBlockIndex.end())
    {
        return 0;
    }
    CBlockMemIndex* pmemIndex = (*mi).second;
    if (!pmemIndex || !pmemIndex->IsInMainChain())
    {
        return 0;
    }

    return pindexBest->nHeight -
           GetMemIndexHeight("SetMerkleBranch", pmemIndex) + 1;
}

bool CTransaction::CheckTransaction(int nNewHeight) const
{
    // Basic checks that don't depend on any context
    if (vin.empty())
        return DoS(10, error("CheckTransaction() : vin empty %s",
                                  GetHash().ToString().c_str()));
    if (vout.empty())
    {
        return DoS(10, error("CheckTransaction() : vout empty %s",
                                  GetHash().ToString().c_str()));
    }
    // Size limits
    if (::GetSerializeSize(*this, SER_NETWORK, PROTOCOL_VERSION) >
                                                    chainParams.MAX_BLOCK_SIZE)
    {
        return DoS(100, error("CheckTransaction() : size limits failed %s",
                                  GetHash().ToString().c_str()));
    }

    // Check for negative or overflow output values
    int64_t nValueOut = 0;
    for (unsigned int i = 0; i < vout.size(); i++)
    {
        const CTxOut& txout = vout[i];
        if (txout.IsEmpty() && !IsCoinBase() && !IsCoinStake())
        {
            return DoS(100, error("CheckTransaction() : txout empty for user transaction %s %u",
                                  GetHash().ToString().c_str(), i));
        }

        int nFork = GetFork(nNewHeight);
        if (nFork < XST_FORK004)
        {
            if ((!txout.IsEmpty()) &&   // not coinbase or coinstake
                 txout.nValue < GetMinOutputAmount(nNewHeight))
            {
                return DoS(100,
                  error("CheckTransaction() : txout.nValue below minimum"));
            }
        }
        else if (nFork < XST_FORKPURCHASE)
        {
            if (txout.nValue < GetMinOutputAmount(nNewHeight))
            {
                return DoS(100,
                  error("CheckTransaction() : txout.nValue negative %s %u",
                                  GetHash().ToString().c_str(), i));
            }
        }
        else
        {
            vector<valtype> vSolutions;
            txnouttype whichType;
            if (Solver(txout.scriptPubKey, whichType, vSolutions))
            {
                if (((whichType >= TX_PURCHASE1) && (whichType <= TX_DISABLE)) ||
                    (whichType == TX_SETMETA) ||
                    (whichType == TX_FEEWORK) ||
                    (whichType == TX_NULL_DATA))
                {
                    if (txout.nValue < 0)
                    {
                      return DoS(100,
                        error("CheckTransaction() : txout.nValue negative %s %u",
                                      GetHash().ToString().c_str(), i));
                    }
                }
                // prevent dusting after purchases start
                else if ((whichType >= TX_PUBKEY) && (whichType <= TX_MULTISIG))
                {
                    if (txout.nValue < GetMinOutputAmount(nNewHeight))
                    {
                      return DoS(100,
                        error("CheckTransaction() : txout.nValue too small %s %u",
                                      GetHash().ToString().c_str(), i));
                    }
                }
            }
        }

        if (txout.nValue > chainParams.MAX_MONEY)
            return DoS(100,
              error("CheckTransaction() : txout.nValue too high %s %u",
                                  GetHash().ToString().c_str(), i));
        nValueOut += txout.nValue;
        if (!MoneyRange(nValueOut))
            return DoS(100,
              error("CheckTransaction() : txout total out of range %s %u",
                                  GetHash().ToString().c_str(), i));
    }

    // Check for duplicate inputs
    set<COutPoint> vInOutPoints;
    BOOST_FOREACH(const CTxIn& txin, vin)
    {
        if (vInOutPoints.count(txin.prevout))
            return false;
        vInOutPoints.insert(txin.prevout);
    }

    if (IsCoinBase())
    {
        if (vin[0].scriptSig.size() < 2 || vin[0].scriptSig.size() > 100)
            return DoS(100,
               error("CheckTransaction() : coinbase script size is invalid %s",
                                  GetHash().ToString().c_str()));
    }
    else
    {
        BOOST_FOREACH(const CTxIn& txin, vin)
            if (txin.prevout.IsNull())
                return DoS(10, error("CheckTransaction() : prevout is null %s",
                                  GetHash().ToString().c_str()));
    }

    return true;
}

int64_t CTransaction::GetMinFee(unsigned int nBlockSize,
                                enum GetMinFee_mode mode,
                                unsigned int nBytes) const
{
    static const unsigned int nMaxBlockSizeGen = chainParams.MAX_BLOCK_SIZE_GEN;
    // Base fee is either MIN_TX_FEE or MIN_RELAY_TX_FEE
    int64_t nBaseFee = (mode == GMF_RELAY) ? chainParams.MIN_RELAY_TX_FEE :
                                             chainParams.MIN_TX_FEE;

    int64_t nMinFee = (1 + (int64_t)nBytes / 1000) * nBaseFee;

    unsigned int nNewBlockSize = nBlockSize + nBytes;

    // Raise the price as the block approaches full
    if (nBlockSize != 1 && nNewBlockSize >= nMaxBlockSizeGen/2)
    {
        if (nNewBlockSize >= nMaxBlockSizeGen)
        {
            return chainParams.MAX_MONEY;
        }
        nMinFee *= nMaxBlockSizeGen / (nMaxBlockSizeGen - nNewBlockSize);
    }

    if (!MoneyRange(nMinFee))
    {
        nMinFee = chainParams.MAX_MONEY;
    }

    return nMinFee;
}

uint32_t CTransaction::GetFeeworkHardness(unsigned int nBlockSize,
                                          enum GetMinFee_mode mode,
                                          unsigned int nBytes) const
{
    // We reserve the last part of the block for money fee transactions,
    // so there is no way to spam blocks full with feeless transactions.
    static const uint64_t nMaxSize = chainParams.FEELESS_MAX_BLOCK_SIZE;
    static const uint64_t nParts = chainParams.FEEWORK_BLOCK_PARTS;
    // jump of feework memory cost, expresed as a percent
    static const uint64_t nJump = chainParams.FEEWORK_COST_PCT_JUMP_PER_PART;

    // The multiplier allows a simplification of, reducing the complexity
    // of the calculation by one addition operation.
    //    cost' += ((cost * jump * 1000) / 1000) / 100
    // The denominator of 100 reflects that jump is expressed as a percentage
    // I.e. (setting A=1000 and B=100):
    //    cost' = cost + ((cost*jump*A) / A) / B)
    //          = (((B*cost/jump + cost) * jump*A ) / A) / B
    //          = (((B*cost + cost*jump) * A) / A) / B
    //          = ((cost * (B + jump) * A) / A) / B
    //          = (cost * (A * (B + jump)) / A) / B
    //          = (cost * multiplier) / (A*B)
    // Where multiplier = A * (B + jump) = 1000 * (100 + jump)
    // Note that we both multiply and divide by 1000 to get at
    // least three digits of precision in the calculation
    // because we are using integer arithmetic.
    static const uint64_t nMultiplier = 1000 * (100 + nJump);

    // cost is the memory cost of the feework
    uint64_t nBaseCost = chainParams.FEELESS_MCOST_MIN;
    if (mode == GMF_RELAY)
    {
        nBaseCost = chainParams.RELAY_FEELESS_MCOST_MIN;
    }

    // comp time increases linearly with memory cost
    uint64_t nCost = (1 + (int64_t)nBytes / 1000) * nBaseCost;

    uint64_t nNewBlockSize = nBlockSize + nBytes;
    if (nNewBlockSize > nMaxSize)
    {
        return (uint64_t)numeric_limits<uint32_t>::max();
    }

    // Exponentially raise the memory hardness of feework as block fills
    // up to 31 steps, at jump percent per step, stepwise compounded.
    // The following loop does steps 2 - 31, counter i expressing which step.
    for (uint64_t i = 2; i <= ((nParts * nNewBlockSize) / nMaxSize); ++i)
    {
        nCost = (nCost * nMultiplier) / 100000;
    }

    // A 1 MB tx in a 1 MB block (4,578,764,800) would slightly
    // exceed the 32 bit max (1<<32 == 4,294,967,296).
    return min(nCost, (uint64_t)numeric_limits<uint32_t>::max());
}

uint64_t CTransaction::GetFeeworkLimit(unsigned int nBlockSize,
                                       enum GetMinFee_mode mode,
                                       unsigned int nBytes) const
{
    // We reserve the last part block for money fee transactions,
    // so there is no way to spam blocks full with feeless transactions.
    static const uint64_t nMaxSize = chainParams.FEELESS_MAX_BLOCK_SIZE;
    static const uint64_t nParts = chainParams.FEEWORK_BLOCK_PARTS;
    // decay of feework limit, expresed as a percent (less than 100%)
    static const uint64_t nDecay = chainParams.FEEWORK_LIMIT_PCT_DECAY_PER_PART;

    // feework limit is the limit of the hash value
    uint64_t nBaseLimit = chainParams.TX_FEEWORK_LIMIT;
    if (mode == GMF_RELAY)
    {
        nBaseLimit = chainParams.RELAY_TX_FEEWORK_LIMIT;
    }

    // difficulty increases (limit decreases) linearly with memory cost
    uint64_t nLimit = nBaseLimit / (1 + (int64_t)nBytes / 1000);

    uint64_t nNewBlockSize = nBlockSize + nBytes;
    if (nNewBlockSize > nMaxSize)
    {
        return 0;
    }

    // Exponentially raise the difficulty of feework as block fills
    // up to 30 steps, at decay percent per step, stepwise compounded
    for (uint64_t i = 1; i < ((nParts * nNewBlockSize) / nMaxSize); ++i)
    {
        nLimit = (nDecay * nLimit) / 100;
    }

    return nLimit;
}

// Feeless transactions have a work proof (feework) as the last
// output. These have the structure [nonce, height, work], where
// the height specifies a particular block. Work is calculated as
//    work: 64 bits argon2d(nonce, hashblock, vin, vout[:-1])
//    hashblock: 256 bit hash of the block at the specified height
//    vin: all inputs, with signatures stripped
//    vout[:-1]: all outputs except for the work proof (last outptut)
// Checks:
//    * work is 8 bytes (work is analogous to the PoW nonce)
//    * height
//         * 4 bytes
//         * height >= best height - 24
//              Allows feeless transactions to be cleared from mempool
//              after 24 blocks if they don't get into a block.
//              This is both a spam prevention measure and allows legit
//              senders to try again in times of high tx volume.
//    * hash
//         * hash == argon2d(work, hashblock, tx*)
//              tx* is tx with
//                 - signatures blanked
//                 - feework output
//         * hash <= max feework limit
//    * feework is last output
//    * only 1 feework per tx
// Returns true if the block holding txindex is in the main chain, or is
// an ancestor of pmemIndexTip. During Reorganize() the branch being
// connected is not yet the main chain (IsInMainChain() relies on pnext,
// which is only updated after the reorg commits), so inputs confirmed
// earlier on that branch must be recognized by ancestry instead.
static bool IsFeeworkInputConfirmed(const CTxIndex& txindex,
                                    const CBlockMemIndex* pmemIndexTip,
                                    CTxDB* ptxdb)
{
    CBlock block;
    if (!block.ReadFromDisk(txindex.pos.nFile, txindex.pos.nBlockPos, false))
    {
        return false;
    }
    CMapBlockIndex::iterator mi = mapBlockIndex.find(block.GetHash());
    if ((mi == mapBlockIndex.end()) || (mi->second == NULL))
    {
        return false;
    }
    const CBlockMemIndex* pmemIndexInput = mi->second;
    if (pmemIndexInput->IsInMainChain())
    {
        return true;
    }
    if (pmemIndexTip == NULL)
    {
        return false;
    }
    int nInputHeight = GetMemIndexHeight("IsFeeworkInputConfirmed",
                                         pmemIndexInput, ptxdb);
    int nHeight = GetMemIndexHeight("IsFeeworkInputConfirmed",
                                    pmemIndexTip, ptxdb);
    const CBlockMemIndex* pmemIndex = pmemIndexTip;
    while (pmemIndex && (nHeight > nInputHeight))
    {
        pmemIndex = pmemIndex->pprev;
        nHeight -= 1;
    }
    return (pmemIndex == pmemIndexInput);
}

bool CTransaction::CheckFeework(Feework &feework,
                                bool fRequired,
                                FeeworkBuffer& buffer,
                                const CBlockMemIndex* pmemIndexBlock,
                                unsigned int nBlockSize,
                                enum GetMinFee_mode mode,
                                bool fCheckDepth,
                                bool fMiner,
                                CTxDB* ptxdb) const
{
    if (vout.empty())
    {
        feework.status = Feework::EMPTY;
        return DoS(100, error("CheckFeework() : no outputs"));
    }

    if (IsCoinBase())
    {
        feework.status = Feework::COINBASE;
        return DoS(100, error("CheckFeework() : tx is coinbase"));
    }

    if (IsCoinStake())
    {
        feework.status = Feework::COINSTAKE;
        return DoS(100, error("CheckFeework() : tx is coinstake"));
    }

    CTxOut txout;
    txnouttype typetxo;
    vector<valtype> vSolutions;
    unsigned int nIndexLast = vout.size() - 1;
    for (unsigned int i = 0; i <= nIndexLast; ++i)
    {
        vSolutions.clear();
        txout = vout[i];
        if (!Solver(txout.scriptPubKey, typetxo, vSolutions))
        {
            feework.status = Feework::INSOLUBLE;
            return error("CheckFeework() : output insoluble");
        }
        if (typetxo == TX_FEEWORK)
        {
            if (i != nIndexLast)
            {
                feework.status = Feework::MISPLACED;
                return DoS(100, error("CheckFeework() : misplaced feework"));
            }
        }
     }

    if (typetxo == TX_FEEWORK)
    {
        if (!fTestNet && (nVersion < CTransaction::FEELESS_VERSION))
        {
            feework.status = Feework::BADVERSION;
            return DoS(100, error("CheckFeework() : bad tx version"));
        }
    }
    else
    {
        if (fRequired)
        {
            feework.status = Feework::MISSING;
            return DoS(100, error("CheckFeework() : missing feework"));
        }
        else
        {
            feework.status = Feework::NONE;
            return true;
        }
    }

    valtype vch = vSolutions.front();
    feework.ExtractFeework(vch);

    int nFork = GetFork(feework.height);

    // this test is OK because feework.height has to be in the best chain
    if (!fTestNet && (nFork < XST_FORKFEELESS))
    {
        feework.status = Feework::BADVERSION;
        return DoS(100, error("CheckFeework(): too soon for feeless"));
    }

    CDiskBlockIndex diskIndex;
    ReadDiskBlockIndex("CheckFeework", pmemIndexBlock, diskIndex);

    if (feework.height > diskIndex.nHeight)
    {
        feework.status = Feework::BLOCKUNKNOWN;
        printf("Feework error at block %d:\n %s\n",
               diskIndex.nHeight,
               pmemIndexBlock->phashBlock->ToString().c_str());
        printf("%s\n", feework.ToString("   ").c_str());
        // No DoS: an honest sender may simply be a block or more ahead.
        return error("CheckFeework() : unknown block %d", feework.height);
    }
    if (fCheckDepth &&
        feework.height < (diskIndex.nHeight - chainParams.FEELESS_MAX_DEPTH))
    {
        feework.status = Feework::BLOCKTOODEEP;
        // No DoS: an honest sender may simply be a block or more behind.
        return error("CheckFeework() : block is too deep");
    }

    const CBlockMemIndex* pmemIndexFeeworkBlock = pmemIndexBlock;
    int nHeight = diskIndex.nHeight;
    while (nHeight > feework.height)
    {
        pmemIndexFeeworkBlock = pmemIndexFeeworkBlock->pprev;
        nHeight -= 1;
    }

    // It's up to the sender to ensure that inputs are confirmed.
    if (fMiner || (nFork >= XST_FORKFEELESS2))
    {
        // TODO: Put whatever we find here into a map that travels
        //       with the TxPriority so we don't have to repeat
        //       these lookups again.
        // Use the caller's txdb when given: inside ConnectBlock() during a
        // reorganization, the tx indices of the branch being connected are
        // only in that txdb's uncommitted batch, invisible to a fresh CTxDB.
        CTxDB txdbLocal("r");
        CTxDB& txdb = ptxdb ? *ptxdb : txdbLocal;
        map<uint256, CTxIndex> mapUnused;
        MapPrevTx mapInputs;
        bool fInvalid;
        if (!FetchInputs(txdb, mapUnused, false, true, mapInputs, fInvalid))
        {
            printf("CheckFeework() : could not fetch inputs for\n  %s\n",
                   GetHash().ToString().c_str());
            feework.status = Feework::INPUTERROR;
            return false;
        }
        MapPrevTx::const_iterator it;
        for (it = mapInputs.begin(); it != mapInputs.end(); ++it)
        {
            if (!IsFeeworkInputConfirmed(it->second.first,
                                         pmemIndexBlock,
                                         &txdb))
            {
                printf("CheckFeework() : input not in main chain for\n  %s",
                       GetHash().ToString().c_str());
                feework.status = Feework::INPUTNOTMAIN;
                return false;
            }
        }
    }

    // Temporary tx used as data for feework hash.
    CTransaction txTmp(*this);

    // Remove the last output (the feework)
    txTmp.vout.pop_back();

    // Blank the sigs.
    // Each will sign the work by virtue of signing the tx hash.
    for (unsigned int i = 0; i < txTmp.vin.size(); i++)
    {
        txTmp.vin[i].scriptSig = CScript();
    }

    CDataStream ss(SER_DISK, CLIENT_VERSION);
    ss << *(pmemIndexFeeworkBlock->phashBlock) << txTmp;

    // dynamic difficulty
    // feework.mcost = chainParams.FEELESS_MCOST_MIN;
    // feework.limit = GetFeeworkLimit(nBlockSize, mode, feework.bytes);

    // dynamic memory hardness
    feework.limit = (mode == GMF_RELAY) ?
                       chainParams.TX_FEEWORK_LIMIT :
                       chainParams.RELAY_TX_FEEWORK_LIMIT;

    feework.GetFeeworkHash(ss, buffer);

    uint32_t mcost = GetFeeworkHardness(nBlockSize, mode, feework.bytes);
    if (!feework.Check(mcost))
    {
        if (feework.IsInsufficient())
        {
            // No DoS here: the hash covers the hash of the referenced block,
            // so the feework is fine if the sender is on another branch.
            // ConnectInputs() adds the DoS if this is for a block, and
            // the "tx" message handler limits how many a peer can send.
            return error("CheckFeework() : insufficient feework");
        }
        return DoS(100, error("CheckFeework() : bad feework: %s",
                              feework.GetStatus()));
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////////
//
// Relay rules for feeless transactions
//
// These don't affect block validation. All of this is protected by cs_main.

// Whether the latest call to CTxMemPool::accept() found insufficient feework
static bool fInsufficientFeework = false;

// Returns false if the last output isn't feework
static bool GetFeeworkHeight(const CTransaction& tx, int& nHeightRet)
{
    if (tx.vout.empty())
    {
        return false;
    }
    txnouttype typetxo;
    vector<valtype> vSolutions;
    if (!Solver(tx.vout.back().scriptPubKey, typetxo, vSolutions) ||
        (typetxo != TX_FEEWORK))
    {
        return false;
    }
    Feework feework;
    feework.ExtractFeework(vSolutions.front());
    nHeightRet = feework.height;
    return true;
}

// If the best block is old, then either the chain has halted, or this node is
// behind or has a bad clock. It can't judge the age of feework in any case.
static bool IsBestBlockTooOldForFeeless()
{
    return (GetAdjustedTime() - (int64_t)pindexBest->nTime) >
           chainParams.FEELESS_MAX_BEST_AGE;
}

static bool IsFeeworkTooDeep(int nFeeworkHeight)
{
    return nFeeworkHeight < (nBestHeight - chainParams.FEELESS_MAX_DEPTH);
}

// For feework that is too deep: true if no node with a good clock would still
// relay it.
static bool IsFeeworkLongOutdated(int nFeeworkHeight)
{
    const int nBlocks = chainParams.FEELESS_MAX_DEPTH + 1;
    const int nHeight = max(nFeeworkHeight, 0);
    CMapBlockLookup::const_iterator itBlock = mapBlockLookup.find(nHeight);
    // the block that made the feework too deep
    CMapBlockLookup::const_iterator itDeep =
        mapBlockLookup.find(nHeight + nBlocks);
    if ((itBlock == mapBlockLookup.end()) || (itDeep == mapBlockLookup.end()))
    {
        return false;
    }
    const int64_t nNow = GetAdjustedTime();
    const int64_t nAge = nNow - GetMemIndexBlockTime("IsFeeworkLongOutdated",
                                                     itBlock->second,
                                                     nullptr);
    const int64_t nAgeDeep = nNow -
                             GetMemIndexBlockTime("IsFeeworkLongOutdated",
                                                  itDeep->second,
                                                  nullptr);
    // The age of the block alone is not enough: after the chain halts for a
    // while, a block from before the halt is old, but not deep yet, so honest
    // nodes still relay feework for it. Without missed slots, the second
    // condition is the same as the first.
    return (nAge > chainParams.FEELESS_BAN_AGE) &&
           (nAgeDeep > (chainParams.FEELESS_BAN_AGE -
                        nBlocks * QP_TARGET_SPACING));
}

// Checked right before a transaction is handed to a peer, because it may have
// been accepted a while ago. True if it is not feeless.
static bool CanRelayFeework(const CTransaction& tx)
{
    int nFeeworkHeight;
    if (!GetFeeworkHeight(tx, nFeeworkHeight))
    {
        return true;
    }
    return !IsBestBlockTooOldForFeeless() &&
           !IsFeeworkTooDeep(nFeeworkHeight) &&
           (nFeeworkHeight <= nBestHeight);
}

// Counts a transaction with insufficient feework from this peer. Returns
// false if there were too many lately to be explained by a reorganization.
// This is by IP address, so that reconnecting doesn't reset the count.
static bool AllowInsufficientFeework(const CNode* pfrom)
{
    static map<CNetAddr, int> mapCounts;
    static int64_t nWindowStart = 0;
    const int64_t nNow = GetTime();
    if ((nNow < nWindowStart) ||
        (nNow >= (nWindowStart + chainParams.FEEWORK_INSUFFICIENT_WINDOW)))
    {
        mapCounts.clear();
        nWindowStart = nNow;
    }
    return ++mapCounts[pfrom->addrConnected] <= chainParams.FEEWORK_MAX_INSUFFICIENT;
}

bool CTxMemPool::accept(CTxDB& txdb, CTransaction &tx,
                        bool fCheckInputs, bool* pfMissingInputs)
{
    fInsufficientFeework = false;
    if (pfMissingInputs)
    {
        *pfMissingInputs = false;
    }

    int nNewHeight = nBestHeight + 1;
    int nFork = GetFork(nNewHeight);

    if (!tx.CheckTransaction(nNewHeight))
    {
        return error("CTxMemPool::accept() : CheckTransaction failed");
    }

    // Coinbase is only valid in a block, not as a loose transaction
    if (tx.IsCoinBase())
    {
        return tx.DoS(100, error("CTxMemPool::accept() : coinbase as individual tx"));
    }

    // ppcoin: coinstake is also only valid in a block, not as a loose transaction
    if (tx.IsCoinStake())
    {
        return tx.DoS(100, error("CTxMemPool::accept() : coinstake as individual tx"));
    }

    // Rather not work on nonstandard transactions (unless -testnet)
    if (!fTestNet && !tx.IsStandard(nNewHeight))
    {
        return error("CTxMemPool::accept() : nonstandard transaction type");
    }

    // Do we already have it?
    uint256 hash = tx.GetHash();
    {
        LOCK(cs);
        if (mapTx.count(hash))
        {
            return false;
        }
    }
    if (fCheckInputs)
    {
        if (txdb.ContainsTx(hash))
        {
            return false;
        }
    }

    // Relay rules for feeless transactions. Transactions that return from
    // disconnected blocks (without fCheckInputs) are exempt.
    int nFeeworkHeight;
    if (fCheckInputs && GetFeeworkHeight(tx, nFeeworkHeight))
    {
        if (IsBestBlockTooOldForFeeless())
        {
            // Refuse it rather than keep it without relaying it, so that
            // the wallet knows at once and can send again later.
            return error("CTxMemPool::accept() : no feeless tx allowed, "
                            "best block is too old\n  %s",
                         hash.ToString().c_str());
        }
        if (IsFeeworkTooDeep(nFeeworkHeight))
        {
            if (IsFeeworkLongOutdated(nFeeworkHeight))
            {
                return tx.DoS(100,
                              error("CTxMemPool::accept() : "
                                       "feework is long outdated\n  %s",
                                    hash.ToString().c_str()));
            }
            // No DoS: an honest sender may simply be a block or more behind.
            return error("CTxMemPool::accept() : feework is too deep\n  %s",
                         hash.ToString().c_str());
        }
    }

    // Check for conflicts with in-memory transactions
    CTransaction* ptxOld = NULL;
    for (unsigned int i = 0; i < tx.vin.size(); i++)
    {
        COutPoint outpoint = tx.vin[i].prevout;
        if (mapNextTx.count(outpoint))
        {
            // Disable replacement feature for now
            return false;

// TODO: Allow replacement?
#if 0
            // Allow replacing with a newer version of the same transaction
            if (i != 0)
            {
                return false;
            }
            ptxOld = mapNextTx[outpoint].ptx;
            if (ptxOld->IsFinal())
            {
                return false;
            }
            if (!tx.IsNewerThan(*ptxOld))
            {
                return false;
            }
            for (unsigned int i = 0; i < tx.vin.size(); i++)
            {
                COutPoint outpoint = tx.vin[i].prevout;

                if (!mapNextTx.count(outpoint) || mapNextTx[outpoint].ptx != ptxOld)
                {
                    return false;
                }
            }
            break;
#endif

        }
    }

    // Like claims, registrations need to be checked for validity
    // to prevent mempool flooding of bad registrations, although
    // these are going to take a reserve of a lot more XST.
    // The all-v-all check would be expensive, but registrations are
    // expensive so they shouldn't cause a non-trivial burden here.
    int64_t nValuePurchases = 0;
    vector<string> vNames;
    map<string, qpos_purchase> mapNames;
    uint32_t N = static_cast<uint32_t>(
                    pregistryMain->GetNumberQualified());
    int64_t nStakerPrice = GetStakerPrice(N, pindexBest->nMoneySupply, nFork);
    if (!tx.CheckPurchases(pregistryMain, nStakerPrice, mapNames))
    {
        if (fDebugQPoS)
        {
            printf("Bad purchase:\n%s\n", tx.ToString().c_str());
        }
        return error("CTxMemPool::accept() : bad purchase");
    }

    if (!mapNames.empty())
    {
        if (mapRegistrations.count(hash) != 0)
        {
            // duplicate hash already checked but check here anyway
            return false;
        }
        map<uint256, vector<string> >::const_iterator it;
        for (it = mapRegistrations.begin(); it != mapRegistrations.end(); ++it)
        {
            vector<string>::const_iterator jt;
            for (jt = it->second.begin(); jt != it->second.end(); ++jt)
            {
                if (mapNames.count(*jt) != 0)
                {
                    // trying to register an alias already in the mempool
                    return false;
                }
            }
        }

        map<string, qpos_purchase>::const_iterator kt;
        for (kt = mapNames.begin(); kt != mapNames.end(); ++kt)
        {
            vNames.push_back(kt->first);
            nValuePurchases += kt->second.value;
        }
        // The names are reserved below, once the tx is accepted.
    }

    MapPrevTx mapInputs;
    map<uint256, CTxIndex> mapUnused;
    bool fInvalid = false;
    if (!tx.FetchInputs(txdb, mapUnused, false, false, mapInputs, fInvalid))
    {
        if (fInvalid)
        {
            return error("accept() : FetchInputs found invalid tx %s",
                                                    hash.ToString().c_str());
        }
        if (pfMissingInputs)
        {
            *pfMissingInputs = true;
        }
        return false;
    }

    // The "input" for a claim is stored in the registry ledger which
    // cannot be deducted from the ledger until the block is accepted into
    // the main chain. Absent any checks, it is possible to spam the mempool
    // with duplicate claims for the same pubkey with different txids.
    // We protect against this "duplicate claim attack" by
    // enforcing that only one claim for a given pubkey
    // can exist in the mempool at once.
    qpos_claim claim;
    if (!tx.CheckClaim(pregistryMain, mapInputs, claim))
    {
        return false;
    }

    if (claim.value > 0)
    {
         map<uint256, CPubKey>::const_iterator it;
         for (it = mapClaims.begin(); it != mapClaims.end(); ++it)
         {
             if (it->second == claim.key)
             {
                 return false;
             }
         }

         if (!pregistryMain->CanClaim(claim.key, claim.value))
         {
             return false;
         }
    }

    // TODO: refactor some duplicate work on claims here
    vector<QPTxDetails> vDeets;
    tx.GetQPTxDetails(0, vDeets);
    if (!vDeets.empty())
    {
        if (tx.HasFeework())
        {
            return error("accept(): qPoS tx rejected: has feework");
        }
        map<string, qpos_purchase> mapPurchasesTx;
        map<unsigned int, vector<qpos_setkey> > mapSetKeysTx;
        map<CPubKey, vector<qpos_claim> > mapClaimsTx;
        map<unsigned int, vector<qpos_setmeta> > mapSetMetasTx;
        vector<QPTxDetails> vDeetsTx;

        if (!tx.CheckQPoS(pregistryMain,
                          mapInputs,
                          GetAdjustedTime(),
                          vDeets,
                          pindexBest,
                          mapPurchasesTx,
                          mapSetKeysTx,
                          mapClaimsTx,
                          mapSetMetasTx,
                          vDeetsTx))
        {
            return error("accept(): checking qPoS failed");
        }
    }

    Feework feework;
    feework.bytes = ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION);

    if (fCheckInputs)
    {
        unsigned int nSize = feework.bytes;
        // Check for non-standard pay-to-script-hash in inputs
        if (!tx.AreInputsStandard(mapInputs) && !fTestNet)
        {
            return error("CTxMemPool::accept(): "
                            "nonstandard transaction input");
        }

        // Note: if you modify this code to accept non-standard transactions, then
        // you should add code here to check that the transaction does a
        // reasonable number of ECDSA signature verifications.

        int64_t nFees = tx.GetValueIn(mapInputs, claim.value) -
                        (tx.GetValueOut() + nValuePurchases);


        // Don't accept it if it can't get into a block
        int64_t txMinFee = tx.GetMinFee(1000, GMF_RELAY, nSize);

        if (nFees < txMinFee)
        {
            // TODO: move all CheckFeework() DoSes to same place (e.g. here)
            tx.CheckFeework(feework, true, bfrFeeworkValidator,
                            pmemIndexBest,
                            1000, GMF_RELAY);
            switch (feework.status)
            {
            case Feework::OK:
                break;
            case Feework::BADVERSION:
                return tx.DoS(100,
                              error("CTxMemPool::accept(): "
                                        "feework not allowed\n  %s, "
                                        "%" PRId64 " < %" PRId64,
                                    hash.ToString().c_str(), nFees, txMinFee));
            case Feework::NONE:
                return tx.DoS(100,
                              error("CTxMemPool::accept(): "
                                        "not enough fees\n  %s, "
                                        "%" PRId64 " < %" PRId64,
                                    hash.ToString().c_str(), nFees, txMinFee));
            case Feework::INSUFFICIENT:
                fInsufficientFeework = true;
                return error("CTxMemPool::accept(): "
                                "not enough feework\n  %s, "
                                "%" PRId64 " < %" PRId64 "\n%s",
                             hash.ToString().c_str(),
                             nFees, txMinFee,
                             feework.ToString("   ").c_str());
            // The following depend on which block this node is at, so two
            // honest nodes a block apart can disagree. Refuse the tx, but
            // don't hold it against the sender. All of these are found
            // before the feework hash and the signatures are checked, so
            // refusing costs little.
            case Feework::BLOCKUNKNOWN:
            case Feework::BLOCKTOODEEP:
            case Feework::INPUTERROR:
            case Feework::INPUTNOTMAIN:
                return error("CTxMemPool::accept(): "
                                "feework not valid at height %d\n  %s\n%s\n",
                             nBestHeight,
                             hash.ToString().c_str(),
                             feework.ToString("   ").c_str());
            default:
                // the feework check will produce more error info if applicable
                return tx.DoS(100,
                              error("CTxMemPool::accept(): "
                                       "not enough fees\n  %s, "
                                       "%" PRId64 " < %" PRId64 "\n%s",
                                    hash.ToString().c_str(),
                                    nFees, txMinFee,
                                    feework.ToString("   ").c_str()));
            }
            if (fDebugFeeless)
            {
               printf("CTxMemPool::accept(): accepting feework\n   %s\n"
                         "   %" PRId64 " < %" PRId64 "\n%s\n",
                      hash.ToString().c_str(), nFees, txMinFee,
                      feework.ToString("      ").c_str());
            }
        }

        unsigned int flags = STANDARD_SCRIPT_VERIFY_FLAGS;
        if (GetFork(nNewHeight) < XST_FORK005)
        {
            flags = flags & ~SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY;
        }

        // Check against previous transactions
        // This is done last to help prevent CPU exhaustion denial-of-service attacks.
        if (!tx.ConnectInputs(txdb, mapInputs, mapUnused, CDiskTxPos(1,1,1),
                              pmemIndexBest, false, false, flags,
                              nValuePurchases, claim.value, feework))
        {
            fInsufficientFeework = feework.IsInsufficient();
            return error("CTxMemPool::accept() : ConnectInputs failed %s",
                         hash.ToString().c_str());
        }
    }  // end check inputs

    // In case feework hasn't been checked, we check it here anyway to ensure
    // the tx is well formed.
    if (!feework.IsChecked())
    {
        if (!tx.CheckFeework(feework, false, bfrFeeworkValidator, pmemIndexBest))
        {
            fInsufficientFeework = feework.IsInsufficient();
            return error("CTxMemPool::accept() : feework rejected");
        }
    }

    // Store transaction in memory
    {
        LOCK(cs);
        if (ptxOld)
        {
            printf("CTxMemPool::accept() : replacing tx %s with new version\n",
                   ptxOld->GetHash().ToString().c_str());
            remove(*ptxOld);
        }
        addUnchecked(hash, tx);
        if (!vNames.empty())
        {
            mapRegistrations[hash] = vNames;
        }
        if (claim.value > 0)
        {
            mapClaims[hash] = claim.key;
        }
        if (feework.IsOK())
        {
            mempool.addFeeless(feework.height, hash);
        }
    }

    ///// are we sure this is ok when loading transactions or restoring block txes
    // If updated, erase old tx from wallet
    if (ptxOld)
    {
        EraseFromWallets(ptxOld->GetHash());
    }

    printf("CTxMemPool::accept() : accepted %s (poolsz %" PRIszu ")\n",
           hash.ToString().c_str(),
           mapTx.size());
    return true;
}

bool CTransaction::AcceptToMemoryPool(CTxDB& txdb, bool fCheckInputs, bool* pfMissingInputs)
{
    return mempool.accept(txdb, *this, fCheckInputs, pfMissingInputs);
}

bool CTxMemPool::addUnchecked(const uint256& hash, CTransaction &tx)
{
    // Add to memory pool without checking anything.  Don't call this directly,
    // call CTxMemPool::accept to properly check the transaction first.
    {
        mapTx[hash] = tx;
        for (unsigned int i = 0; i < tx.vin.size(); i++)
            mapNextTx[tx.vin[i].prevout] = CInPoint(&mapTx[hash], i);
        nTransactionsUpdated++;
    }
    return true;
}


bool CTxMemPool::remove(const CTransaction &tx, bool fRecursive)
{
    // Remove transaction from memory pool
    {
        LOCK(cs);
        uint256 hash = tx.GetHash();
        if (mapTx.count(hash))
        {
            if (fRecursive)
            {
                for (unsigned int i = 0; i < tx.vout.size(); i++)
                {
                    map<COutPoint, CInPoint>:: iterator it =
                                                       mapNextTx.find(COutPoint(hash, i));
                    if (it != mapNextTx.end())
                            remove(*it->second.ptx, true);
                }
            }
            BOOST_FOREACH(const CTxIn& txin, tx.vin)
            {
                mapNextTx.erase(txin.prevout);
            }
            mapTx.erase(hash);
            nTransactionsUpdated++;
        }
        // The following are cheap and non recursive
        //   so they are done without checking mapTx, etc.
        // Note also that mapFeeless is scanned and cleared every block,
        //    so there is no need to clear the hash here, which would
        //    require expensive all v. all checking.
        mapClaims.erase(hash);
        mapRegistrations.erase(hash);
    }
    return true;
}

bool CTxMemPool::removeConflicts(const CTransaction &tx)
{
    // Remove transactions which depend on inputs of tx, recursively
    LOCK(cs);
    BOOST_FOREACH(const CTxIn &txin, tx.vin)
    {
        map<COutPoint, CInPoint>::iterator it = mapNextTx.find(txin.prevout);
        if (it != mapNextTx.end()) {
            const CTransaction &txConflict = *it->second.ptx;
            if (txConflict != tx)
                remove(txConflict, true);
        }
    }
    return true;
}

void CTxMemPool::clear()
{
    LOCK(cs);
    mapTx.clear();
    mapNextTx.clear();
    mapClaims.clear();
    mapRegistrations.clear();
    mapFeeless.clear();
    ++nTransactionsUpdated;
}

void CTxMemPool::queryHashes(vector<uint256>& vtxid)
{
    vtxid.clear();

    LOCK(cs);
    vtxid.reserve(mapTx.size());
    for (map<uint256, CTransaction>::iterator mi = mapTx.begin();
            mi != mapTx.end(); ++mi)
    {
        vtxid.push_back((*mi).first);
    }
}

int CTxMemPool::removeInvalidPurchases()
{
    uint32_t N = static_cast<uint32_t>(
                    pregistryMain->GetNumberQualified());
    int nFork = GetFork(pindexBest->nHeight + 1);
    int64_t nStakerPrice = GetStakerPrice(N, pindexBest->nMoneySupply, nFork);
    set<uint256> setToRemove;
    map<uint256, CTransaction>::iterator it;
    LOCK(cs);
    for (it = mapTx.begin(); it != mapTx.end(); ++it)
    {
        CTransaction& tx = it->second;
        map<string, qpos_purchase> mapPurchases;
        if (!tx.CheckPurchases(pregistryMain, nStakerPrice, mapPurchases))
        {
            // maps iterate sorted by key, so no need to do more
            setToRemove.insert(it->first);
        }
        // FIXME: this will be unnecessary after FORK_PURCHASE3
        BOOST_FOREACH(const PAIRTYPE(string, qpos_purchase)& item,
                      mapPurchases)
        {
            string strUnused;
            if (!pregistryMain->AliasIsAvailable(item.first, strUnused))
            {
                setToRemove.insert(it->first);
            }

        }
    }
    BOOST_FOREACH(const uint256& txid, setToRemove)
    {
        if (exists(txid))
        {
            remove(mapTx[txid]);
            if (fDebugQPoS)
            {
                printf("CTxMempool::removeInvalidPurchase():\n  %s\n",
                       txid.GetHex().c_str());
            }
        }
    }
    return setToRemove.size();
}

// Removes claims that the registry no longer allows, e.g. because another
// claim for the same key got into a block. Claims don't conflict by inputs, so
// otherwise such a claim would stay and keep out later claims for its key.
int CTxMemPool::removeInvalidClaims()
{
    LOCK(cs);
    vector<uint256> vToRemove;
    map<uint256, CPubKey>::const_iterator it;
    for (it = mapClaims.begin(); it != mapClaims.end(); ++it)
    {
        map<uint256, CTransaction>::const_iterator mi = mapTx.find(it->first);
        // GetClaimIn() is the value of the only claim
        if ((mi == mapTx.end()) ||
            !pregistryMain->CanClaim(it->second, mi->second.GetClaimIn()))
        {
            vToRemove.push_back(it->first);
        }
    }
    BOOST_FOREACH(const uint256& txid, vToRemove)
    {
        if (exists(txid))
        {
            // copy, because remove() deletes the original
            const CTransaction tx = mapTx[txid];
            remove(tx, true);
        }
        mapClaims.erase(txid);
        if (fDebugQPoS)
        {
            printf("CTxMempool::removeInvalidClaims():\n  %s\n",
                   txid.GetHex().c_str());
        }
    }
    return vToRemove.size();
}

bool CTxMemPool::addFeeless(const int nHeight, const uint256& txid)
{
    return mapFeeless[nHeight].insert(txid).second;
}

int CTxMemPool::removeOldFeeless()
{
    static const int MAXDEPTH = chainParams.FEELESS_MAX_DEPTH;
    set<uint256> setTxToRemove;
    set<int> setHeightToRemove;
    MapFeeless::iterator it;
    LOCK(cs);
    for (it = mapFeeless.begin(); it != mapFeeless.end(); ++it)
    {
        if ((nBestHeight - it->first) <= MAXDEPTH)
        {
            // maps iterate sorted by key, so no need to do more
            break;
        }
        setTxToRemove.insert(it->second.begin(), it->second.end());
        setHeightToRemove.insert(it->first);
    }
    BOOST_FOREACH(const uint256& txid, setTxToRemove)
    {
        if (exists(txid))
        {
            remove(mapTx[txid]);
            if (fDebugFeeless)
            {
                printf("CTxMempool::removeOldFeeless():\n  %s\n",
                       txid.GetHex().c_str());
            }
        }
    }
    BOOST_FOREACH(const int& height, setHeightToRemove)
    {
        mapFeeless.erase(height);
        if (fDebugFeeless)
        {
            printf("CTxMempool::removeOldFeeless(): height=%d\n", height);
        }
    }
    return setTxToRemove.size();
}

int CMerkleTx::GetDepthInMainChainINTERNAL(CBlockMemIndex*& pmemIndexRet) const
{
    if (hashBlock == 0 || nIndex == -1)
    {
        return 0;
    }

    // Find the block it claims to be in
    CMapBlockIndex::iterator mi = mapBlockIndex.find(hashBlock);
    if (mi == mapBlockIndex.end())
    {
        return 0;
    }
    CBlockMemIndex* pmemIndex = (*mi).second;
    if (!pmemIndex || !pmemIndex->IsInMainChain())
    {
        return 0;
    }

    CDiskBlockIndex diskIndex;
    ReadDiskBlockIndex("GetDepthInMainChainINTERNAL", pmemIndex, diskIndex);

    // Make sure the merkle branch connects to this block
    if (!fMerkleVerified)
    {
        if (CBlock::CheckMerkleBranch(GetHash(), vMerkleBranch, nIndex) !=
            diskIndex.hashMerkleRoot)
        {
            return 0;
        }
        fMerkleVerified = true;
    }

    pmemIndexRet = pmemIndex;
    return pindexBest->nHeight - diskIndex.nHeight + 1;
}

int CMerkleTx::GetDepthInMainChain(CBlockMemIndex*& pmemIndexRet) const
{
    int nResult = GetDepthInMainChainINTERNAL(pmemIndexRet);
    if (nResult == 0 && !mempool.exists(GetHash()))
    {
        return -1;
    }
    return nResult;
}

int CMerkleTx::GetBlocksToMaturity() const
{
    if (!(IsCoinBase() || IsCoinStake()))
    {
        return 0;
    }
    return max(0, (nCoinbaseMaturity + 20) - GetDepthInMainChain());
}

bool CMerkleTx::AcceptToMemoryPool(CTxDB& txdb, bool fCheckInputs)
{
    if (fClient)
    {
        printf("CMerkleTx(): fClient was unexpectedly true\n");
        assert(0);  // FIXME: is fClient ever true????
        if (!IsInMainChain() && !ClientConnectInputs())
        {
            return false;
        }
        return CTransaction::AcceptToMemoryPool(txdb, false);
    }
    else
    {
        return CTransaction::AcceptToMemoryPool(txdb, fCheckInputs);
    }
}

bool CMerkleTx::AcceptToMemoryPool()
{
    CTxDB txdb("r");
    return AcceptToMemoryPool(txdb);
}

bool CWalletTx::AcceptWalletTransaction(CTxDB& txdb, bool fCheckInputs)
{
    {
        LOCK(mempool.cs);
        // Add previous supporting transactions first
        BOOST_FOREACH (CMerkleTx& tx, vtxPrev)
        {
            if (!(tx.IsCoinBase() || tx.IsCoinStake()))
            {
                uint256 hash = tx.GetHash();
                if (!mempool.exists(hash) && !txdb.ContainsTx(hash))
                {
                    tx.AcceptToMemoryPool(txdb, fCheckInputs);
                }
            }
        }
        return AcceptToMemoryPool(txdb, fCheckInputs);
    }
    return false;
}

bool CWalletTx::AcceptWalletTransaction()
{
    CTxDB txdb("r");
    return AcceptWalletTransaction(txdb);
}

int CTxIndex::GetDepthInMainChain() const
{
    // Read block header
    CBlock block;
    if (!block.ReadFromDisk(pos.nFile, pos.nBlockPos, false))
    {
        return 0;
    }
    // Find the block in the index
    CMapBlockIndex::iterator mi = mapBlockIndex.find(block.GetHash());
    if (mi == mapBlockIndex.end())
    {
        return 0;
    }
    CBlockMemIndex* pmemIndex = (*mi).second;
    if (!pmemIndex || !pmemIndex->IsInMainChain())
    {
        return 0;
    }
    return 1 + nBestHeight -
           GetMemIndexHeight("GetDepthInMainChain", pmemIndex);
}

// Return transaction in tx, and if it was found inside a block, its hash is placed in hashBlock
bool GetTransaction(const uint256 &hash, CTransaction &tx,
                    uint256 &hashBlock, unsigned int &nTimeBlock)
{
    {
        LOCK(cs_main);
        {
            LOCK(mempool.cs);
            if (mempool.lookup(hash, tx))
            {
                return true;
            }
        }
        CTxDB txdb("r");
        CTxIndex txindex;
        if (tx.ReadFromDisk(txdb, COutPoint(hash, 0), txindex))
        {
            CBlock block;
            if (block.ReadFromDisk(txindex.pos.nFile, txindex.pos.nBlockPos, false))
            {
                hashBlock = block.GetHash();
                nTimeBlock = block.GetBlockTime();
            }
            return true;
        }
    }
    return false;
}


//////////////////////////////////////////////////////////////////////////////
//
// CBlock and CBlockIndex
//

CBlockMemIndex* FindBlockByHeight(int nHeight)
{
    nHeight = max(0, nHeight);

    CMapBlockLookup::iterator it = mapBlockLookup.find(nHeight);

    if (it == mapBlockLookup.end())
    {
        if (fDebug)
        {
            // This should never happen: no block of nHeight in the lookup
            printf("FindBlockByHeight() : TSNH no block at %d\n", nHeight);
        }
        if (nHeight > nBestHeight)
        {
            return pmemIndexBest;
        }
        return pmemIndexGenesisBlock;
    }
    return it->second;
}


bool CBlock::ReadFromDisk(const CBlockIndex* pindex,
                           bool fReadTransactions)
{
    if (!fReadTransactions)
    {
        *this = pindex->GetBlockHeader();
        return true;
    }
    if (!ReadFromDisk(pindex->nFile, pindex->nBlockPos, fReadTransactions))
    {
        return false;
    }
    if (GetHash() != pindex->GetBlockHash())
    {
        return error("CBlock::ReadFromDisk() : GetHash() doesn't match index");
    }
    return true;
}

bool CBlock::ReadFromDisk(const CBlockMemIndex* pmemIndex,
                          bool fReadTransactions)
{
    CDiskBlockIndex diskIndex;
    ReadDiskBlockIndex("ReadFromDisk", pmemIndex, diskIndex);
    return ReadFromDisk(&diskIndex, fReadTransactions);
}


// Total serialized size of the blocks in mapOrphanBlocks
static uint64_t nOrphanBlocksSize = 0;

static void AddOrphanBlock(const uint256& hash, CBlock* pblock)
{
    if (!mapOrphanBlocks.insert(make_pair(hash, pblock)).second)
    {
        delete pblock;
        return;
    }
    mapOrphanBlocksByPrev.insert(make_pair(pblock->hashPrevBlock, pblock));
    nOrphanBlocksSize += ::GetSerializeSize(*pblock,
                                            SER_NETWORK,
                                            PROTOCOL_VERSION);
}

// Removes the block from all orphan block containers and deletes it.
static void EraseOrphanBlock(const uint256& hash)
{
    map<uint256, CBlock*>::iterator it = mapOrphanBlocks.find(hash);
    if (it == mapOrphanBlocks.end())
    {
        return;
    }
    CBlock* pblock = it->second;
    typedef multimap<uint256, CBlock*>::iterator ByPrevIterator;
    pair<ByPrevIterator, ByPrevIterator> range =
        mapOrphanBlocksByPrev.equal_range(pblock->hashPrevBlock);
    for (ByPrevIterator jt = range.first; jt != range.second; ++jt)
    {
        if (jt->second == pblock)
        {
            mapOrphanBlocksByPrev.erase(jt);
            break;
        }
    }
    setStakeSeenOrphan.erase(pblock->GetProofOfStake());
    nOrphanBlocksSize -= ::GetSerializeSize(*pblock,
                                            SER_NETWORK,
                                            PROTOCOL_VERSION);
    mapOrphanBlocks.erase(it);
    delete pblock;
}

// True if the block is held until its parent arrives. If the parent is in the
// index already, then the block should be processed when it is sent again.
static bool IsWaitingOrphanBlock(const uint256& hash)
{
    map<uint256, CBlock*>::const_iterator it = mapOrphanBlocks.find(hash);
    return (it != mapOrphanBlocks.end()) &&
           (mapBlockIndex.count(it->second->hashPrevBlock) == 0);
}

// Evicts random orphan blocks until they are within the limits given.
// An evicted block that is needed gets requested again.
unsigned int LimitOrphanBlocks(unsigned int nMaxBlocks, uint64_t nMaxSize)
{
    unsigned int nEvicted = 0;
    while (!mapOrphanBlocks.empty() &&
           ((mapOrphanBlocks.size() > nMaxBlocks) ||
            (nOrphanBlocksSize > nMaxSize)))
    {
        map<uint256, CBlock*>::iterator it =
            mapOrphanBlocks.lower_bound(GetRandHash());
        if (it == mapOrphanBlocks.end())
        {
            it = mapOrphanBlocks.begin();
        }
        EraseOrphanBlock(uint256(it->first));
        ++nEvicted;
    }
    return nEvicted;
}

//////////////////////////////////////////////////////////////////////////////
//
// Bad copies of blocks
//
// The block hash does not cover the scriptSigs, because txids leave them out.
// So a block that fails to connect may be a damaged copy of a good block with
// the same hash. The failure of a copy must not keep the good one out.
//
// All of this is protected by cs_main.

// Blocks that are in the index, but whose stored copy could not be read or
// connected, so that another copy is wanted.
static set<uint256> setBlocksWanted;
static const unsigned int MAX_BLOCKS_WANTED = 1000;

// Hashes of the full contents (with signatures) of copies proven invalid
static set<uint256> setBadBlockCopies;
static deque<uint256> vBadBlockCopies;
static const unsigned int MAX_BAD_BLOCK_COPIES = 5000;

// The block that failed in the latest call to SetBestChain(), if any
static CBlockMemIndex* pmemIndexConnectFailed = NULL;

// Block to request from the peer that is being served, if not 0
static uint256 hashAskForCopy = 0;

static uint256 GetBlockCopyHash(const CBlock& block)
{
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << block;
    return Hash(ss.begin(), ss.end());
}

static bool IsBadBlockCopy(const CBlock& block)
{
    return !setBadBlockCopies.empty() &&
           (setBadBlockCopies.count(GetBlockCopyHash(block)) != 0);
}

// Called when the stored copy of a block can't be read or connected.
static void BlockCopyFailed(CBlockMemIndex* pmemIndex,
                            const CBlock* pblock = NULL)
{
    pmemIndexConnectFailed = pmemIndex;
    hashAskForCopy = pmemIndex->GetBlockHash();
    if (setBlocksWanted.size() >= MAX_BLOCKS_WANTED)
    {
        setBlocksWanted.erase(setBlocksWanted.begin());
    }
    setBlocksWanted.insert(hashAskForCopy);

    // Remember only copies that are proven invalid. Other failures can have
    // local causes, and then the same copy may be fine the next time.
    if (pblock && pblock->nDoS)
    {
        uint256 hashCopy = GetBlockCopyHash(*pblock);
        if (setBadBlockCopies.insert(hashCopy).second)
        {
            vBadBlockCopies.push_back(hashCopy);
            if (vBadBlockCopies.size() > MAX_BAD_BLOCK_COPIES)
            {
                setBadBlockCopies.erase(vBadBlockCopies.front());
                vBadBlockCopies.pop_front();
            }
        }
    }
}

// True if a new copy may replace the stored one of a block in the index
static bool CanReplaceBlockCopy(const CBlockMemIndex* pmemIndex)
{
    return !pmemIndex->IsInMainChain() &&
           ((pmemIndex->pprev && (pmemIndex->pprev == pmemIndexBest)) ||
            (setBlocksWanted.count(pmemIndex->GetBlockHash()) != 0));
}

// Requests a good copy of a block that failed to connect while handling
// a message of this peer.
static void AskForBlockCopy(CNode* pfrom)
{
    if (pfrom && (hashAskForCopy != 0))
    {
        pfrom->AskFor(CInv(MSG_BLOCK, hashAskForCopy));
    }
    hashAskForCopy = 0;
}

uint256 static GetOrphanRoot(const CBlock* pblock)
{
    // Work back to the first block in the orphan chain
    while (mapOrphanBlocks.count(pblock->hashPrevBlock))
    {
        pblock = mapOrphanBlocks[pblock->hashPrevBlock];
    }
    return pblock->GetHash();
}


// ppcoin: find block wanted by given orphan block
uint256 WantedByOrphan(const CBlock* pblockOrphan)
{
    // Work back to the first block in the orphan chain
    while (mapOrphanBlocks.count(pblockOrphan->hashPrevBlock))
    {
        pblockOrphan = mapOrphanBlocks[pblockOrphan->hashPrevBlock];
    }
    return pblockOrphan->hashPrevBlock;
}


int generateMTRandom(unsigned int s, int range)
{
    boost::random::mt19937 gen(s);
    boost::random::uniform_int_distribution<> dist(0, range);
    return dist(gen);
}



// miner's coin base reward based on nHeight
// note: PoS started before PoW, so not every block was PoW before 5461
// 1 - 10: 23300 XST per block
//           Total premine = 233000
// 11 - 260: 16 XST per block
// 261 - 1700: 8000 XST per block
// 1701 - 3140: 4000 XST per block
// 3141 - 4580: 2000 XST per block
// 4581 - 5460: 1000 XST per block
// 5461+ : Proof of Stake with 20% APY earnings on stake
int64_t GetProofOfWorkReward(int nHeight, int64_t nFees)
{
    int64_t nSubsidy = 0 * COIN;

    int nFork = GetFork(nHeight);

    if (fTestNet)
    {
        if (nHeight == 0)
        {
            nSubsidy = 16 * COIN;
        }
        else if (nFork < XST_FORK002)
        {
            nSubsidy = 90000 * COIN;
        }
    }
    else
    {
        if (nHeight == 0)
        {
            nSubsidy = 16 * COIN;  // genesis block coinbase is unspendable
        }
        else if (nHeight <= 10)
        {
            nSubsidy = 23300 * COIN;  // Blocks 1-10 are premine
        }
        else if (nHeight <= 260)
        {
            nSubsidy = 16 * COIN;  // 4 hr Low Reward Period for Fairness
        }
        else if (nHeight <= 1700)
        {
            nSubsidy = 8000 * COIN;
        }
        else if (nHeight <= 3140)
        {
            nSubsidy = 4000 * COIN;
        }
        else if (nHeight <= 4580)
        {
            nSubsidy = 2000 * COIN;
        }
        else if (nFork < XST_FORK002)
        {
            nSubsidy = 1000 * COIN;  // was 1 coin
        }
    }

    return nSubsidy + nFees;
}

// miner's coin stake reward based on nBits and coin age spent (coin-days)
// simple algorithm, not depend on the diff
int64_t GetProofOfStakeReward(int64_t nCoinAge, unsigned int nBits)
{
    int64_t nRewardCoinYear;
    nRewardCoinYear = fTestNet
                          ? chainParams.MAX_STEALTH_PROOF_OF_STAKE_TESTNET
                          : chainParams.MAX_STEALTH_PROOF_OF_STAKE_MAINNET;
    int64_t nSubsidy = nCoinAge * nRewardCoinYear / 365;

    if (fDebug && GetBoolArg("-printcreation"))
    {
        printf("GetProofOfStakeReward(): create=%s nCoinAge=%" PRId64
               " nBits=%d\n",
               FormatMoney(nSubsidy).c_str(),
               nCoinAge,
               nBits);
    }

    return nSubsidy;
}

int64_t GetQPoSReward(const CBlockMemIndex *pmemIndexPrev)
{
    // qPoS 5s blocks per year (365.25 * 24 * 60 * 60/5)
    static const int64_t BPY = 6311520;
    // 1% inflation (1/100)
    static const int64_t divisor = BPY * RECIPROCAL_QPOS_INFLATION;
    if (pmemIndexPrev == nullptr)
    {
        return 0;
    }
    return GetMemIndexMoneySupply("GetQPoSReward", pmemIndexPrev) / divisor;
}

int64_t GetStakerPrice(uint32_t N, int64_t nSupply, int nFork, bool fPurchase)
{
    // testnet
    //    1) stakers 1 to 22: 1st tier price (discount)
    //    2) stakers 23 to 86: 2nd tier price (no discount)
    //    3) stakers 87 to 214: 3rd tier price (premium)
    //    4) stakers 215 to 470: 4th tier price (unaffordable)
    static const uint32_t TIER1_T = 22;
    static const uint32_t TIER2_T = 64;
    static const int64_t K_SCALE_T = 4000;
    static const int64_t K_INCENTIVE_T = 200;
    // mainnet
    //    1) stakers 1 to 11: 1st tier price (big discount)
    //    2) stakers 12 to 43: 2nd tier price (discount)
    //    3) stakers 44 to 107: 3rd tier price (no discount)
    //    4) stakers 108 to 235: 4th tier price (premium)
    //    5) stakers 236 to 491: 5th tier price (unaffordable)
    static const uint32_t TIER1_M = 11;
    static const uint32_t TIER2_M = 32;
    static const int64_t K_SCALE_M = 12000;
    static const int64_t K_INCENTIVE_M = 64;
    // Excpeted fraction of the money supply increase waiting on a purchase.
    // Based on 5 second blocks, this is about 10 min meaning if you have
    // to wait 10 min for a purchase this estimate will still be enough.
    // Adds less than 0.2 XST to the price of a 50,000 XST staker.
    static const int64_t INVERSE_WAIT_INCREASE = 3153600;
    static const int64_t K_SCALE = fTestNet ? K_SCALE_T : K_SCALE_M;
    static const int64_t K_INCENTIVE = fTestNet ? K_INCENTIVE_T : K_INCENTIVE_M;
    static const uint32_t K_TIER = fTestNet ? (TIER2_T - TIER1_T) :
                                              (TIER2_M - TIER1_M);
    int64_t blen = static_cast<int64_t>(bit_length(N + K_TIER));
    if (fPurchase)
    {
        nSupply += (nSupply / INVERSE_WAIT_INCREASE);
    }
    if (nFork >= XST_FORKPURCHASE3)
    {
        return COIN * ((((nSupply / COIN) / K_SCALE) * (blen - 1)) +
                       (K_INCENTIVE * N));
    }
    return ((nSupply / K_SCALE) * (blen - 1)) + (K_INCENTIVE * N);
}

static const int64_t nTargetTimespan = 60 * 30; // 30 blocks
static const int64_t nTargetSpacingWorkMax = 3 * nStakeTargetSpacing;

//
// maximum nBits value could possible be required nTime after
// minimum proof-of-work required was nBase
//
unsigned int ComputeMaxBits(CBigNum bnTargetLimit,
                            unsigned int nBase,
                            int64_t nTime)
{
    CBigNum bnResult;
    bnResult.SetCompact(nBase);
    bnResult *= 2;
    while (nTime > 0 && bnResult < bnTargetLimit)
    {
        // Maximum 200% adjustment per day/10...because block times 1/10 PPC
        bnResult *= 2;
        nTime -= 24 * 60 * 6;
    }
    if (bnResult > bnTargetLimit)
    {
        bnResult = bnTargetLimit;
    }
    return bnResult.GetCompact();
}

//
// minimum amount of work that could possibly be required nTime after
// minimum proof-of-work required was nBase
//
unsigned int ComputeMinWork(unsigned int nBase, int64_t nTime)
{
    return ComputeMaxBits(bnProofOfWorkLimit, nBase, nTime);
}

//
// minimum amount of stake that could possibly be required nTime after
// minimum proof-of-stake required was nBase
//
unsigned int ComputeMinStake(unsigned int nBase, int64_t nTime, unsigned int nBlockTime)
{
    return ComputeMaxBits(bnProofOfStakeLimit, nBase, nTime);
}


// ppcoin: find last block index up to pindex
const CBlockMemIndex* GetLastBlockIndex(const CBlockMemIndex* pmemIndex,
                                        bool fProofOfStake)
{
    const CBlockMemIndex* pmemIndexLast = pmemIndex;
    while (pmemIndexLast && pmemIndexLast->pprev &&
           IsMemIndexProofOfStake("GetLastBlockIndex", pmemIndexLast) !=
               fProofOfStake)
    {
        pmemIndexLast = pmemIndexLast->pprev;
    }
    return pmemIndexLast;
}

void GetLastBlockIndex(const CBlockMemIndex* pmemIndex,
                       CDiskBlockIndex& diskIndexLast,
                       bool fProofOfStake)
{
    const CBlockMemIndex* pmemIndexLast = GetLastBlockIndex(pmemIndex,
                                                            fProofOfStake);
    ReadDiskBlockIndex("GetLastBlockIndex", pmemIndexLast, diskIndexLast);
}


unsigned int GetNextTargetRequired(const CBlockMemIndex* pmemIndexLast,
                                   bool fProofOfStake)
{
    CBigNum bnTargetLimit = bnProofOfWorkLimit;

    if (fProofOfStake)
    {
        // Proof-of-Stake blocks has own target limit since nVersion=3
        // supermajority on mainNet and always on testNet
        bnTargetLimit = bnProofOfStakeLimit;
    }

    if (pmemIndexLast == NULL)
    {
        return bnTargetLimit.GetCompact();  // genesis block
    }

    const CBlockMemIndex* pmemIndexPrev = GetLastBlockIndex(pmemIndexLast,
                                                            fProofOfStake);
    if (pmemIndexPrev->pprev == NULL)
    {
        return bnTargetLimit.GetCompact();  // first block
    }

    const CBlockMemIndex* pmemIndexPrevPrev = GetLastBlockIndex(
        pmemIndexPrev->pprev,
        fProofOfStake);

    if (pmemIndexPrevPrev->pprev == NULL)
    {
        return bnTargetLimit.GetCompact();  // second block
    }

    CTxDB txdb("r");
    CDiskBlockIndex diskIndexLast;
    ReadDiskBlockIndex("GetNextTargetRequired",
                       pmemIndexLast,
                       diskIndexLast,
                       &txdb);
    CDiskBlockIndex diskIndexPrev;
    ReadDiskBlockIndex("GetNextTargetRequired",
                       pmemIndexPrev,
                       diskIndexPrev,
                       &txdb);
    CDiskBlockIndex diskIndexPrevPrev;
    ReadDiskBlockIndex("GetNextTargetRequired",
                       pmemIndexPrevPrev,
                       diskIndexPrevPrev,
                       &txdb);

    int64_t nActualSpacing = diskIndexPrev.GetBlockTime() - diskIndexPrevPrev.GetBlockTime();

    if (nActualSpacing < 0)
    {
        // printf(">> nActualSpacing = %" PRI64d " corrected to 1.\n",
        // nActualSpacing);
        nActualSpacing = 1;
    }
    else if (nActualSpacing > nTargetTimespan)
    {
        // printf(">> nActualSpacing = %" PRI64d " corrected to nTargetTimespan
        // (900).\n", nActualSpacing);
        nActualSpacing = nTargetTimespan;
    }

    // ppcoin: target change every block
    // ppcoin: retarget with exponential moving toward target spacing
    CBigNum bnNew;
    bnNew.SetCompact(diskIndexPrev.nBits);

    int64_t nTargetSpacing = fProofOfStake
                                 ? nStakeTargetSpacing
                                 : min(nTargetSpacingWorkMax,
                                       ((int64_t) nStakeTargetSpacing *
                                        (1 + diskIndexLast.nHeight -
                                         diskIndexPrev.nHeight)));

    int64_t nInterval = nTargetTimespan / nTargetSpacing;
    bnNew *= ((nInterval - 1) * nTargetSpacing + nActualSpacing +
              nActualSpacing);
    bnNew /= ((nInterval + 1) * nTargetSpacing);

    if (bnNew > bnTargetLimit)
    {
        bnNew = bnTargetLimit;
    }

    return bnNew.GetCompact();
}

bool CheckProofOfWork(uint256 hash, unsigned int nBits)
{
    if (hash == hashGenesisBlock)
    {
        return true;
    }

    CBigNum bnTarget;
    bnTarget.SetCompact(nBits);

    // Check range
    if (bnTarget <= 0 || bnTarget > bnProofOfWorkLimit)
    {
        return error("CheckProofOfWork() : nBits below minimum work");
    }

    // Check proof of work matches claimed amount
    if (hash > bnTarget.getuint256())
    {
        printf("CheckProofOfWork() : block %s\n", hash.GetHex().c_str());
        return error("CheckProofOfWork() : hash doesn't match nBits");
    }

    return true;
}

// Return maximum amount of blocks that other nodes claim to have
int GetNumBlocksOfPeers()
{
    return max(cPeerBlockCounts.median(),
               Checkpoints::GetTotalBlocksEstimate());
}

bool IsInitialBlockDownload()
{
    int nBack = (GetFork(nBestHeight) < XST_FORKQPOS) ?
                   chainParams.LATEST_INITIAL_BLOCK_DOWNLOAD_TIME :
                   chainParams.LATEST_INITIAL_BLOCK_DOWNLOAD_TIME_QPOS;
    if (pindexBest == NULL)
    {
        return true;
    }
    static CBlockMemIndex* pmemIndexLastBest = pmemIndexBest;
    static int nLastUpdate = GetMemIndexTime("IsInitialBlockDownload",
                                             pmemIndexLastBest);
    if (pmemIndexLastBest != pmemIndexBest)
    {
        nLastUpdate = GetMemIndexTime("IsInitialBlockDownload",
                                      pmemIndexLastBest);
        pmemIndexLastBest = pmemIndexBest;
    }
    int nTime = GetTime();
    // covers future drift-type edge cases
    return ((nTime - nLastUpdate) > nBack) ||
           ((nTime - (int) pindexBest->nTime) > nBack);
}

void static InvalidChainFound(CTxDB& txdb, CBlockMemIndex* pmemIndexNew)
{
    CDiskBlockIndex diskIndexNew;
    ReadDiskBlockIndex("InvalidChainFound", pmemIndexNew, diskIndexNew, &txdb);
    if (diskIndexNew.bnChainTrust > bnBestInvalidTrust)
    {
        bnBestInvalidTrust = diskIndexNew.bnChainTrust;
        CTxDB().WriteBestInvalidTrust(bnBestInvalidTrust);
        uiInterface.NotifyBlocksChanged();
    }

    printf(
        "InvalidChainFound(): invalid block=%s height=%d trust=%s date=%s\n",
        pmemIndexNew->GetBlockHash().ToString().c_str(),
        diskIndexNew.nHeight,
        diskIndexNew.bnChainTrust.ToString().c_str(),
        DateTimeStrFormat("%x %H:%M:%S", diskIndexNew.GetBlockTime()).c_str());
    printf(
        "InvalidChainFound():  current best=%s height=%d trust=%s date=%s\n",
        hashBestChain.ToString().c_str(),
        nBestHeight,
        bnBestChainTrust.ToString().c_str(),
        DateTimeStrFormat("%x %H:%M:%S", pindexBest->GetBlockTime()).c_str());
}

void CBlock::UpdateTime()
{
    nTime = max(GetBlockTime(), GetAdjustedTime());
}


bool CTransaction::DisconnectInputs(CTxDB& txdb)
{
    // Relinquish previous transactions' spent pointers
    if (!IsCoinBase())
    {
        BOOST_FOREACH(const CTxIn& txin, vin)
        {
            COutPoint prevout = txin.prevout;

            // Get prev txindex from disk
            CTxIndex txindex;
            if (!txdb.ReadTxIndex(prevout.hash, txindex))
            {
                // There is no good reason to fail here, as a problem
                // here has no influence on the transaction (i.e. this
                // transaction) that is disconnecting from its inputs.
                printf("DisconnectInputs() : WARNING ReadtxIndex failed\n  %s",
                       prevout.hash.ToString().c_str());
                return true;
            }

            if (prevout.n >= txindex.vSpent.size())
            {
                return error("DisconnectInputs() : prevout.n %d out of range\n  %s",
                             prevout.n,
                             prevout.hash.ToString().c_str());
            }

            // Mark outpoint as not spent
            txindex.vSpent[prevout.n].SetNull();

            // Write back
            if (!txdb.UpdateTxIndex(prevout.hash, txindex))
            {
                return error("DisconnectInputs() : UpdateTxIndex failed\n %s",
                             prevout.hash.ToString().c_str());
            }
        }
    }

    return true;
}


bool CTransaction::FetchInputs(CTxDB& txdb, const map<uint256, CTxIndex>& mapTestPool,
                               bool fBlock, bool fMiner, MapPrevTx& inputsRet, bool& fInvalid) const
{
    // FetchInputs can return false either because we just haven't seen some inputs
    // (in which case the transaction should be stored as an orphan)
    // or because the transaction is malformed (in which case the transaction should
    // be dropped).  If tx is definitely invalid, fInvalid will be set to true.
    fInvalid = false;

    if (IsCoinBase())
    {
        return true; // Coinbase transactions have no inputs to fetch.
    }

    for (unsigned int i = 0; i < vin.size(); i++)
    {
        COutPoint prevout = vin[i].prevout;
        if (inputsRet.count(prevout.hash))
        {
            continue; // Got it already
        }

        // Read txindex
        CTxIndex& txindex = inputsRet[prevout.hash].first;
        bool fFound = true;
        if ((fBlock || fMiner) && mapTestPool.count(prevout.hash))
        {
            // Get txindex from current proposed changes
            txindex = mapTestPool.find(prevout.hash)->second;
        }
        else
        {
            // Read txindex from txdb
            fFound = txdb.ReadTxIndex(prevout.hash, txindex);
        }
        if (!fFound && (fBlock || fMiner))
        {
            return fMiner ? false :
                            error("FetchInputs() : %s prev tx %s index entry not found",
                                  GetHash().ToString().c_str(),
                                  prevout.hash.ToString().c_str());
        }

        // Read txPrev
        CTransaction& txPrev = inputsRet[prevout.hash].second;
        if (!fFound || txindex.pos == CDiskTxPos(1,1,1))
        {
            // Get prev tx from single transactions in memory
            {
                LOCK(mempool.cs);
                if (!mempool.lookup(prevout.hash, txPrev))
                    return error("FetchInputs() : %s mempool Tx prev not found %s",
                                 GetHash().ToString().c_str(),
                                 prevout.hash.ToString().c_str());
            }
            if (!fFound)
            {
                txindex.vSpent.resize(txPrev.vout.size());
            }
        }
        else
        {
            // Get prev tx from disk
            if (!txPrev.ReadFromDisk(txindex.pos))
                return error("FetchInputs() : %s ReadFromDisk prev tx %s failed",
                             GetHash().ToString().c_str(),
                             prevout.hash.ToString().c_str());
        }
    }

    // Make sure all prevout.n indexes are valid:
    for (unsigned int i = 0; i < vin.size(); i++)
    {
        const COutPoint prevout = vin[i].prevout;
        assert(inputsRet.count(prevout.hash) != 0);
        const CTxIndex& txindex = inputsRet[prevout.hash].first;
        const CTransaction& txPrev = inputsRet[prevout.hash].second;
        if (prevout.n >= txPrev.vout.size() || prevout.n >= txindex.vSpent.size())
        {
            // Revisit this if/when transaction replacement is implemented and allows
            // adding inputs:
            fInvalid = true;
            return DoS(100,
                       error("FetchInputs() : tx %s prevout.n %d out of range, "
                             "prev vout size: %" PRIszu ", spent size: "
                             "%" PRIszu ", prev tx %s (%s)",
                             GetHash().ToString().c_str(), prevout.n,
                             txPrev.vout.size(), txindex.vSpent.size(),
                             prevout.hash.ToString().c_str(),
                             txPrev.GetHash().ToString().c_str()));
        }
    }

    return true;
}


int64_t CTransaction::GetValueIn(const MapPrevTx& inputs, int64_t nClaim) const
{
    if (IsCoinBase())
    {
        return 0;
    }

    if (nClaim == 0)
    {
        qpos_claim claim;
        CheckClaim(pregistryMain, inputs, claim);
        nClaim = claim.value;
    }

    int64_t nResult = nClaim;
    for (unsigned int i = 0; i < vin.size(); i++)
    {
        nResult += GetOutputFor(vin[i], inputs).nValue;
    }
    return nResult;
}

int64_t CTransaction::GetClaimIn() const
{
    int64_t nValue = 0;
    txnouttype typetxo;
    vector<valtype> vSolutions;
    for (unsigned int i = 0; i < vout.size(); ++i)
    {
        // seriously, no checks
        Solver(vout[i].scriptPubKey, typetxo, vSolutions);
        if (typetxo == TX_CLAIM)
        {
            qpos_claim claim;
            ExtractClaim(vSolutions.front(), claim);
            nValue += claim.value;
        }
    }
    return nValue;
}


unsigned int CTransaction::GetP2SHSigOpCount(const MapPrevTx& inputs) const
{
    if (IsCoinBase())
    {
        return 0;
    }

    unsigned int nSigOps = 0;
    for (unsigned int i = 0; i < vin.size(); i++)
    {
        const CTxOut& prevout = GetOutputFor(vin[i], inputs);
        if (prevout.scriptPubKey.IsPayToScriptHash())
            nSigOps += prevout.scriptPubKey.GetSigOpCount(vin[i].scriptSig);
    }
    return nSigOps;
}

bool CTransaction::ConnectInputs(CTxDB& txdb, MapPrevTx inputs,
                                 map<uint256, CTxIndex>& mapTestPool,
                                 const CDiskTxPos& posThisTx,
                                 const CBlockMemIndex* pmemIndexBlock,
                                 bool fBlock, bool fMiner,
                                 unsigned int flags,
                                 int64_t nValuePurchases, int64_t nClaim,
                                 Feework& feework,
                                 bool fInBlock)
{
    CDiskBlockIndex diskIndex;
    ReadDiskBlockIndex("ConnectInputs", pmemIndexBlock, diskIndex, &txdb);
    // Take over previous transactions' spent pointers
    // fBlock is true when this is called from AcceptBlock when a new best-block is added to the blockchain
    // fMiner is true when called from the internal bitcoin miner
    // ... both are false when called from CTransaction::AcceptToMemoryPool
    unsigned int nTxTime = HasTimestamp() ? GetTxTime() : diskIndex.nTime;
    if (!IsCoinBase())
    {
        int64_t nValueIn = 0;
        int64_t nFees = 0;
        for (unsigned int i = 0; i < vin.size(); i++)
        {
            COutPoint prevout = vin[i].prevout;
            assert(inputs.count(prevout.hash) > 0);
            CTxIndex& txindex = inputs[prevout.hash].first;
            CTransaction& txPrev = inputs[prevout.hash].second;

            if (prevout.n >= txPrev.vout.size() ||
                prevout.n >= txindex.vSpent.size())
            {
                return DoS(100, error("ConnectInputs() : %s prevout.n out of range %d %"
                                          PRIszu " %" PRIszu " prev tx %s\n%s",
                                      GetHash().ToString().c_str(), prevout.n,
                                      txPrev.vout.size(), txindex.vSpent.size(),
                                      prevout.hash.ToString().c_str(),
                                      txPrev.ToString().c_str()));
            }

            // If prev is coinbase or coinstake, check that it's matured
            if (txPrev.IsCoinBase() || txPrev.IsCoinStake())
            {
                int nHeight = diskIndex.nHeight;
                const int nMinHeight = nHeight - nCoinbaseMaturity;
                for (const CBlockMemIndex* pmemIndex = pmemIndexBlock;
                     pmemIndex && (nHeight > nMinHeight);
                     pmemIndex = pmemIndex->pprev)
                {
                    if ((pmemIndex->nBlockPos == txindex.pos.nBlockPos) &&
                        (pmemIndex->nFile == txindex.pos.nFile))
                    {
                        return error("ConnectInputs() : tried to spend %s at depth %d",
                                     txPrev.IsCoinBase() ? "coinbase" : "coinstake",
                                     diskIndex.nHeight - nHeight);
                    }
                    nHeight -= 1;
                }
            }

            // check is meaningless if one or the other has no timestamp
            if (txPrev.HasTimestamp() && HasTimestamp())
            {
                // ppcoin: check transaction timestamp
                if (txPrev.GetTxTime() > nTxTime)
                {
                    return DoS(100,
                               error("ConnectInputs() : "
                                        "transaction timestamp earlier than input transaction"));
                }
            }

            if (txPrev.vout[prevout.n].IsEmpty() &&
                (GetFork(nBestHeight + 1) >= XST_FORK005))
            {
                return DoS(1, error("ConnectInputs() : special marker is not spendable"));
            }

            // Check for negative or overflow input values
            nValueIn += txPrev.vout[prevout.n].nValue;
            if (!MoneyRange(txPrev.vout[prevout.n].nValue) || !MoneyRange(nValueIn))
            {
                return DoS(100, error("ConnectInputs() : txin values out of range"));
            }
        }

        // The first loop above does all the inexpensive checks.
        // Only if ALL inputs pass do we perform expensive ECDSA signature checks.
        // Helps prevent CPU exhaustion attacks.
        for (unsigned int i = 0; i < vin.size(); i++)
        {
            COutPoint prevout = vin[i].prevout;
            assert(inputs.count(prevout.hash) > 0);
            CTxIndex& txindex = inputs[prevout.hash].first;
            CTransaction& txPrev = inputs[prevout.hash].second;

            // Check for conflicts (double-spend)
            // This doesn't trigger the DoS code on purpose; if it did, it would make it easier
            // for an attacker to attempt to split the network.
            if (!txindex.vSpent[prevout.n].IsNull())
            {
                return fMiner ? false :
                                error("ConnectInputs() : %s prev tx already used at %s",
                                      GetHash().ToString().c_str(),
                                      txindex.vSpent[prevout.n].ToString().c_str());
            }

            // Skip ECDSA signature verification when connecting blocks (fBlock=true)
            // before the last blockchain checkpoint. This is safe because block merkle hashes are
            // still computed and checked, and any change will be caught at the next checkpoint.
            if (!(fBlock && (nBestHeight < Checkpoints::GetTotalBlocksEstimate())))
            {
                // Verify signature
                if (!VerifySignature(txPrev, *this, i, flags, 0))
                {
                    return DoS(100,error("ConnectInputs() : %s VerifySignature failed",
                               GetHash().ToString().c_str()));
                }
            }

            // Mark outpoints as spent
            txindex.vSpent[prevout.n] = posThisTx;

            // Write back
            if (fBlock || fMiner)
            {
                mapTestPool[prevout.hash] = txindex;
            }
        }

        if (IsCoinStake())
        {
            // ppcoin: coin stake tx earns reward instead of paying fee
            uint64_t nCoinAge;
            if (!GetCoinAge(txdb, diskIndex.nTime, nCoinAge))
            {
                return error("ConnectInputs() : %s unable to get coin age for coinstake",
                             GetHash().ToString().c_str());
            }
            int64_t nStakeReward = GetValueOut() - nValueIn;
            if (nStakeReward > (GetProofOfStakeReward(nCoinAge,
                                                     diskIndex.nBits) -
                                GetMinFee() + chainParams.MIN_TX_FEE))
            {
                return DoS(100, error("ConnectInputs() : %s stake reward exceeded",
                                      GetHash().ToString().c_str()));
            }
        }
        else
        {
            int64_t nTxCredit = nValueIn + nClaim;
            int64_t nTxDebit = GetValueOut() + nValuePurchases;
            if (nTxCredit < nTxDebit)
            {
                return DoS(100, error("ConnectInputs() : %s value in < value out",
                                      GetHash().ToString().c_str()));
            }

            // Tally transaction fees
            int64_t nTxFee = nTxCredit - nTxDebit;
            if (nTxFee < 0)
            {
                return DoS(100, error("ConnectInputs() : %s nTxFee < 0",
                                      GetHash().ToString().c_str()));
            }

            // ppcoin: enforce transaction fees for every block
            if (nTxFee < GetMinFee())
            {
                // The feework may have already been checked.
                if (!feework.IsChecked())
                {
                    feework.bytes = ::GetSerializeSize(*this,
                                                       SER_NETWORK,
                                                       PROTOCOL_VERSION);
                    CheckFeework(feework, true, bfrFeeworkValidator,
                                 (fInBlock && pmemIndexBlock->pprev) ?
                                       pmemIndexBlock->pprev : pmemIndexBlock,
                                 1, GMF_BLOCK, true, false, &txdb);
                }
                if (feework.IsInsufficient())
                {
                    return fBlock
                           ? DoS(100,
                                 error("ConnectInputs() : "
                                          "%s not enough feework\n%s\n",
                                       GetHash().ToString().c_str(),
                                       feework.ToString("   ").c_str()))
                           : false;
                }
                else if (!feework.IsOK())
                {
                    return fBlock
                           ? DoS(100,
                                 error("ConnectInputs() : "
                                 "%s not paying required fee=%s, paid=%s",
                                 GetHash().ToString().c_str(),
                                 FormatMoney(GetMinFee()).c_str(),
                                 FormatMoney(nTxFee).c_str()))
                           : false;
                }
                if (fDebugFeeless)
                {
                   printf("ConnectInputs(): feework\n   %s\n%s\n",
                          GetHash().ToString().c_str(),
                          feework.ToString("      ").c_str());
                }
            }

            nFees += nTxFee;
            if (!MoneyRange(nFees))
            {
                return DoS(100, error("ConnectInputs() : nFees out of range"));
            }
        }
    }

    return true;
}


bool CTransaction::ClientConnectInputs()
{
    if (IsCoinBase())
    {
        return false;
    }

    // Take over previous transactions' spent pointers
    {
        LOCK(mempool.cs);
        int64_t nValueIn = 0;
        for (unsigned int i = 0; i < vin.size(); i++)
        {
            // Get prev tx from single transactions in memory
            COutPoint prevout = vin[i].prevout;
            if (!mempool.exists(prevout.hash))
                return false;
            CTransaction& txPrev = mempool.lookup(prevout.hash);

            if (prevout.n >= txPrev.vout.size())
                return false;

            unsigned int flags = STANDARD_SCRIPT_VERIFY_FLAGS;
            if (GetFork(nBestHeight + 1) < XST_FORK005)
            {
                 flags = flags & ~SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY;
            }

            // Verify signature
            if (!VerifySignature(txPrev, *this, i, flags, 0))
                return error("ClientConnectInputs() : VerifySignature failed");

            nValueIn += txPrev.vout[prevout.n].nValue;

            if (!MoneyRange(txPrev.vout[prevout.n].nValue) || !MoneyRange(nValueIn))
                return error("ClientConnectInputs() : txin values out of range");
        }
        if (GetValueOut() > nValueIn)
            return false;
    }

    return true;
}

bool CBlock::DisconnectBlock(CTxDB& txdb, CBlockIndex* pindex)
{
    // Disconnect in reverse order
    for (int i = vtx.size() - 1; i >= 0; --i)
    {
        if (!vtx[i].DisconnectInputs(txdb))
        {
            return false;
        }
    }

    // Update block index on disk without changing it in memory.
    // The memory index structure will be changed after the db commits.
    if (pindex->pprev)
    {
        CDiskBlockIndex diskIndexPrev;
        ReadDiskBlockIndex("CBlock::DisconnectBlock",
                           pindex->pprev,
                           diskIndexPrev,
                           &txdb);
        diskIndexPrev.hashNext = 0;
        // This must be part of the transaction. Otherwise the main chain
        // stays cut on disk if the reorganization fails and is aborted.
        if (!WriteDiskBlockIndex("CBlock::DisconnectBlock",
                                 pindex->pprev,
                                 diskIndexPrev,
                                 &txdb,
                                 false))
        {
            return error("DisconnectBlock() : WriteDiskBlockIndex failed");
        }
    }

    // ppcoin: clean up wallet after disconnecting coinstake
    BOOST_FOREACH(CTransaction& tx, vtx)
    {
        SyncWithWallets(tx, this, false, false);
    }

    // The explore index is opened in Step 9 of AppInit2(); blocks
    // disconnected before then (Step 7) are caught up there.
    if (fWithExploreAPI && CExploreDB::IsOpen())
    {
        ExploreDisconnectBlock(txdb, this);
    }

    // Defer removing tx indexes until after block is fully disconnected.
    BOOST_FOREACH(CTransaction& tx, vtx)
    {
        // Remove transaction from index
        // This can fail if a duplicate of this transaction was in a chain that got
        // reorganized away. This is only possible if this transaction was completely
        // spent, so erasing it would be a no-op anyway.
        txdb.EraseTxIndex(tx);
    }

    if (fDebugExplore)
    {
        printf("DisconnectBlock(): %s done\n", pindex->GetBlockHash().ToString().c_str());
    }

    return true;
}

bool CBlock::ConnectBlock(CTxDB& txdb, CBlockMemIndex* pmemIndex,
                          QPRegistry *pregistryTemp, bool fJustCheck)
{
    vector<QPTxDetails> vDeets;

    CDiskBlockIndex diskIndex;
    ReadDiskBlockIndex("ConnectBlock", pmemIndex, diskIndex, &txdb);
    CDiskBlockIndex diskIndexPrev;
    if (pmemIndex->pprev)
    {
        ReadDiskBlockIndex("ConnectBlock",
                           pmemIndex->pprev,
                           diskIndexPrev,
                           &txdb);
    }

    // Check it again in case a previous version let a bad block in
    // fCheckSig was always true here by default
    if (!CheckBlock(pregistryTemp, vDeets, pmemIndex->pprev,
                    !fJustCheck, !fJustCheck, true, !fJustCheck))
    {
        return false;
    }

    unsigned int flags = SCRIPT_VERIFY_NOCACHE | STANDARD_SCRIPT_VERIFY_FLAGS;
    unsigned int nFork = GetFork(nBestHeight + 1);
    if (nFork < XST_FORK005)
    {
        flags = flags & ~SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY;
    }

    // Do not allow blocks that contain transactions which 'overwrite' older transactions,
    // unless those are already completely spent.
    // If such overwrites are allowed, coinbases and transactions depending upon those
    // can be duplicated to remove the ability to spend the first instance -- even after
    // being sent to another address.
    // See BIP30 and http://r6.ca/blog/20120206T005236Z.html for more information.
    // This logic is not necessary for memory pool transactions, as AcceptToMemoryPool
    // already refuses previously-known transaction ids entirely.
    // This rule was originally applied all blocks whose timestamp was after March 15, 2012, 0:00 UTC.
    // Now that the whole chain is irreversibly beyond that time it is applied to all blocks except the
    // two in the chain that violate it. This prevents exploiting the issue against nodes in their
    // initial block download.
    bool fEnforceBIP30 = true; // Always active in Stealth
    bool fStrictPayToScriptHash = true; // Always active in Stealth

    //// issue here: it doesn't know the version
    unsigned int nTxPos;
    if (fJustCheck)
    {
        // FetchInputs treats CDiskTxPos(1,1,1) as a special "refer to memorypool" indicator
        // Since we're just checking the block and not actually connecting it,
        // it might not (and probably shouldn't) be on the disk to get the transaction from
        nTxPos = 1;
    }
    else
    {
        CBlock blockTemp;
        blockTemp.nVersion = GetMemIndexVersion("ConnectBlock", pmemIndex, &txdb);
        nTxPos = pmemIndex->nBlockPos +
                 ::GetSerializeSize(blockTemp, SER_DISK, CLIENT_VERSION) -
                 (2 * GetSizeOfCompactSize(0)) +
                 GetSizeOfCompactSize(vtx.size());
    }

    // Although ordered by hash, mapQueuedChanges fills in the order
    // of vtx, so FetchInputs() implicitly enforces that inputs for
    // a transaction from the same block must have a lower index
    // in vtx than said transaction.
    map<uint256, CTxIndex> mapQueuedChanges;
    int64_t nFees = 0;
    int64_t nValueIn = 0;
    int64_t nValueOut = 0;
    int64_t nValuePurchases = 0;
    int64_t nValueClaims = 0;
    unsigned int nSigOps = 0;
    BOOST_FOREACH(CTransaction& tx, vtx)
    {
        uint256 hashTx = tx.GetHash();

        if (fEnforceBIP30) {
            CTxIndex txindexOld;
            if (txdb.ReadTxIndex(hashTx, txindexOld)) {
                BOOST_FOREACH(CDiskTxPos &pos, txindexOld.vSpent)
                    if (pos.IsNull())
                        return false;
            }
        }

        nSigOps += tx.GetLegacySigOpCount();
        if (nSigOps > chainParams.MAX_BLOCK_SIGOPS)
            return DoS(100, error("ConnectBlock() : too many sigops"));

        CDiskTxPos posThisTx(pmemIndex->nFile, pmemIndex->nBlockPos, nTxPos);
        if (!fJustCheck)
            nTxPos += ::GetSerializeSize(tx, SER_DISK, CLIENT_VERSION);

        MapPrevTx mapInputs;
        if (tx.IsCoinBase())
        {
            nValueOut += tx.GetValueOut();
        }
        else
        {
            bool fInvalid;
            if (!tx.FetchInputs(txdb, mapQueuedChanges, true, false, mapInputs, fInvalid))
                return false;

            if (fStrictPayToScriptHash)
            {
                // Add in sigops done by pay-to-script-hash inputs;
                // this is to prevent a "rogue miner" from creating
                // an incredibly-expensive-to-validate block.
                nSigOps += tx.GetP2SHSigOpCount(mapInputs);
                if (nSigOps > chainParams.MAX_BLOCK_SIGOPS)
                    return DoS(100, error("ConnectBlock() : too many sigops"));
            }

            qpos_claim claim;
            claim.value = 0;
            if (!tx.IsCoinStake())
            {
                if (!tx.CheckClaim(pregistryTemp, mapInputs, claim))
                {
                    return error("ConnectBlock() : bad claim");
                }

                if (claim.value != 0)
                {
                    nValueClaims += claim.value;
                }
            }

            int64_t nTxValuePurchases = 0;
            int64_t nTxValueIn = tx.GetValueIn(mapInputs, claim.value);
            int64_t nTxValueOut = tx.GetValueOut();
            nValueIn += nTxValueIn;
            nValueOut += nTxValueOut;
            if (!tx.IsCoinStake())
            {
                uint32_t N = static_cast<uint32_t>(
                                pregistryTemp->GetNumberQualified());
                int64_t nPrice = GetStakerPrice(N,
                                                diskIndexPrev.nMoneySupply,
                                                nFork);
                map<string, qpos_purchase> mapPurchases;
                if (!tx.CheckPurchases(pregistryTemp, nPrice, mapPurchases))
                {
                    if (fDebugQPoS)
                    {
                        printf("Bad purchase:\n%s\n", tx.ToString().c_str());
                    }
                    return error("ConnectBlock() : bad purchase");
                }
                map<string, qpos_purchase>::const_iterator it;
                for (it = mapPurchases.begin(); it != mapPurchases.end(); ++it)
                {
                    nTxValuePurchases += it->second.value;
                }

                nValuePurchases += nTxValuePurchases;
                nFees += nTxValueIn - (nTxValueOut + nTxValuePurchases);
            }

            Feework feework;
            if (!tx.ConnectInputs(txdb, mapInputs, mapQueuedChanges,
                                  posThisTx, pmemIndex, true, false,
                                  flags, nTxValuePurchases, claim.value,
                                  feework, true))
            {
                // Peers only relay blocks they connected themselves, so
                // whoever sent a block with an invalid tx is to blame.
                return tx.nDoS ? DoS(min(tx.nDoS, 100), false) : false;
            }
        }

        mapQueuedChanges[hashTx] = CTxIndex(posThisTx, tx.vout.size());
    }


    // XST: track money supply and mint amount info
    // mint & supply: claims are included in nValueIn to make accounting easier
    //                elsewhere, so they must be subtracted from nValueIn here
    if (diskIndex.IsProofOfWork())
    {
        // XST: PoW miners keep fees
        diskIndex.nMint = nValueOut + nValuePurchases - (nValueIn - nValueClaims);
    }
    else
    {
        // XST: non-PoW blocks burn fees
        diskIndex.nMint = nValueOut + nValuePurchases + nFees - (nValueIn - nValueClaims);
    }
    // supply
    //   - fees are not considered here because they are captured by values out and in
    if (nFork >= XST_FORKPURCHASE3)
    {
        // FIXME: need to calculate correct money supply retroactively and
        //        move this test to GetStakerPrice
        diskIndex.nMoneySupply = (pmemIndex->pprev ? diskIndexPrev.nMoneySupply : 0) +
                                  nValueOut - (nValueIn - nValueClaims);
    }
    else
    {
        // purchases were mistakenly added to nValueIn
        diskIndex.nMoneySupply = (pmemIndex->pprev ? diskIndexPrev.nMoneySupply : 0) +
                                   nValueOut - (nValuePurchases + nValueIn - nValueClaims);
    }

    diskIndex.vDeets = vDeets;

    if (!WriteDiskBlockIndex("ConnectBlock",
                             pmemIndex,
                             diskIndex,
                             &txdb,
                             false))
    {
        return error("ConnectBlock() : WriteBlockIndex for pmemIndex failed");
    }

    // ppcoin: fees are not collected by miners as in bitcoin
    // ppcoin: fees are destroyed to compensate the entire network
    if (fDebug && GetBoolArg("-printcreation"))
    {
        printf("ConnectBlock() : destroy=%s nFees=%" PRId64 "\n",
               FormatMoney(nFees).c_str(), nFees);
    }

    if (fJustCheck)
    {
        return true;
    }

    // Write queued txindex changes
    for (map<uint256, CTxIndex>::iterator mi = mapQueuedChanges.begin();
         mi != mapQueuedChanges.end();
         ++mi)
    {
        if (!txdb.UpdateTxIndex((*mi).first, (*mi).second))
        {
            return error("ConnectBlock() : UpdateTxIndex failed");
        }
    }

    // Update block index on disk for hash next without changing the block
    // index in memory.
    if (pmemIndex->pprev)
    {
        diskIndexPrev.hashNext = pmemIndex->GetBlockHash();
        if (!WriteDiskBlockIndex("ConnectBlock",
                                 pmemIndex->pprev,
                                 diskIndexPrev,
                                 &txdb,
                                 false))
        {
            return error("ConnectBlock() : WriteBlockIndex failed");
        }
    }

    // Watch for transactions paying to me
    BOOST_FOREACH(CTransaction& tx, vtx)
    {
        SyncWithWallets(tx, this, true);
    }

    if (fDebugExplore)
    {
        printf("ConnectBlock(): %s done\n",
               pmemIndex->GetBlockHash().ToString().c_str());
    }


    // see DisconnectBlock()
    if (fWithExploreAPI && CExploreDB::IsOpen())
    {
        ExploreConnectBlock(txdb, this);
    }

    return true;
}

bool static Reorganize(CTxDB& txdb,
                       CBlockMemIndex* pmemIndexNew,
                       CBlockMemIndex* &pmemIndexReplayRet)
{
    printf("REORGANIZE\n");

    // Find the fork
    CBlockMemIndex* pfork = pmemIndexBest;
    int nForkHeight = GetMemIndexHeight("Reorganize", pfork, &txdb);
    CBlockMemIndex* plonger = pmemIndexNew;
    int nLongerHeight = GetMemIndexHeight("Reorganize", plonger, &txdb);
    while (pfork != plonger)
    {
        while (nLongerHeight > nForkHeight)
        {
            if (plonger->pprev == nullptr)
            {
                if (plonger == pmemIndexGenesisBlock)
                {
                    return error("Reorganize() : TSNH "
                                 "plonger is genesis block");
                }
                return error(strprintf(
                    "Reorganize() : TSNH plonger->pprev is null, "
                    "plonger=\n  %s",
                    plonger->GetBlockHash().ToString().c_str()));
            }
            plonger = plonger->pprev;
            nLongerHeight -= 1;
        }
        if (pfork == plonger)
        {
            break;
        }
        if (pfork->pprev == nullptr)
        {
            if (pfork == pmemIndexGenesisBlock)
            {
                return error("Reorganize() : TSNH pfork is genesis block");
            }
            return error(strprintf(
                "Reorganize() : TSNH pfork->pprev is null, pfork=\n  %s",
                pfork->GetBlockHash().ToString().c_str()));
        }
        pfork = pfork->pprev;
        nForkHeight -= 1;
    }

    // List of what to disconnect (ends up descending by height)
    vector<CBlockMemIndex*> vDisconnect;
    for (CBlockMemIndex* pmemIndex = pmemIndexBest;
         pmemIndex != pfork;
         pmemIndex = pmemIndex->pprev)
    {
        vDisconnect.push_back(pmemIndex);
    }

    //  List of what to connect (ends up ascending by height)
    vector<CBlockMemIndex*> vConnect;
    for (CBlockMemIndex* pmemIndex = pmemIndexNew;
         pmemIndex != pfork;
         pmemIndex = pmemIndex->pprev)
    {
        vConnect.push_back(pmemIndex);
    }
    reverse(vConnect.begin(), vConnect.end());

    if (pfork->pnext)
    {
        printf("REORGANIZE: Disconnect %" PRIszu " blocks\n   %s to\n   %s\n",
               vDisconnect.size(),
               pindexBest->GetBlockHash().ToString().c_str(),
               pfork->pnext->GetBlockHash().ToString().c_str());
        printf("REORGANIZE: Fork at \n   %s\n",
               pfork->GetBlockHash().ToString().c_str());
        printf("REORGANIZE: Connect %" PRIszu " blocks\n   %s to\n   %s\n",
               vConnect.size(),
               pfork->pnext->GetBlockHash().ToString().c_str(),
               pmemIndexNew->GetBlockHash().ToString().c_str());
    }
    else
    {
        printf("REORGANIZE: Disconnect %" PRIszu " blocks\n   %s to\n   %s->next\n",
               vDisconnect.size(),
               pindexBest->GetBlockHash().ToString().c_str(),
               pfork->GetBlockHash().ToString().c_str());
        printf("REORGANIZE: Connect %" PRIszu " blocks\n   %s->next to\n   %s\n",
               vConnect.size(),
               pfork->GetBlockHash().ToString().c_str(),
               pmemIndexNew->GetBlockHash().ToString().c_str());
    }

    // Disconnect shorter branch
    list<CTransaction> vResurrect;
    // iterate from top down

    BOOST_FOREACH(CBlockMemIndex* pmemIndex, vDisconnect)
    {

        CDiskBlockIndex diskIndex;
        ReadDiskBlockIndex("Reorganize", pmemIndex, diskIndex, &txdb);

        CBlock block;
        if (!block.ReadFromDisk(&diskIndex))
        {
            return error("Reorganize() : ReadFromDisk for disconnect failed");
        }

        if (!block.DisconnectBlock(txdb, &diskIndex))
        {
            return error("Reorganize() : DisconnectBlock failed\n  %s",
                         diskIndex.GetBlockHash().ToString().c_str());
        }

        // Queue memory transactions to resurrect
        BOOST_REVERSE_FOREACH(const CTransaction& tx, block.vtx)
        {
            if (!(tx.IsCoinBase() || tx.IsCoinStake()) &&
                diskIndex.nHeight > Checkpoints::GetTotalBlocksEstimate())
            {
                vResurrect.push_front(tx);
            }
        }
    }

    // registry must replay from at least the fork
    pmemIndexReplayRet = pfork;

    AUTO_PTR<QPRegistry> pregistryTemp(new QPRegistry());
    if (!pregistryTemp.get())
    {
        return error("Reorganize() : creating temp registry failed");
    }
    CBlockMemIndex *pmemIndexFork;
    CBlockMemIndex *pmemIndexCurrent;
    if (!RewindRegistry(txdb,
                        pregistryTemp.get(),
                        pfork,
                        pfork,
                        QPRegistry::ALL_SNAPS,
                        pmemIndexFork,
                        pmemIndexCurrent))
    {
        return error("Reorganize() : could not rewind registry to fork");
    }

    // Connect longer branch from bottom up
    vector<CTransaction> vDelete;
    for (unsigned int i = 0; i < vConnect.size(); i++)
    {
        CBlockMemIndex* pmemIndex = vConnect[i];
        CBlock block;
        if (!block.ReadFromDisk(pmemIndex))
        {
            BlockCopyFailed(pmemIndex);
            return error("Reorganize() : ReadFromDisk for connect failed");
        }

        if (!block.ConnectBlock(txdb, pmemIndex, pregistryTemp.get()))
        {
            // Invalid block
            BlockCopyFailed(pmemIndex, &block);
            return error("Reorganize() : ConnectBlock %s failed",
                         pmemIndex->GetBlockHash().ToString().c_str());
        }

        // Queue memory transactions to delete
        BOOST_FOREACH(const CTransaction& tx, block.vtx)
        {
            vDelete.push_back(tx);
        }

        CDiskBlockIndex diskIndex;
        ReadDiskBlockIndex("Reorganize", pmemIndex, diskIndex, &txdb);

        if (!pregistryTemp->UpdateOnNewBlock(&diskIndex,
                                             QPRegistry::ALL_SNAPS,
                                             true,
                                             true))
        {
            return error("Reorganize() : Update to %s failed",
                         pmemIndex->GetBlockHash().ToString().c_str());
        }

        printf("Reorganize(): connected %s\n",
               pmemIndex->GetBlockHash().ToString().c_str());
    }

    if (!txdb.WriteHashBestChain(pmemIndexNew->GetBlockHash()))
    {
        return error("Reorganize() : WriteHashBestChain failed");
    }

    // Make sure it's successfully written to disk before changing memory structure
    if (!txdb.TxnCommit())
    {
        return error("Reorganize() : TxnCommit failed");
    }

    // Disconnect shorter branch from top down
    BOOST_FOREACH(CBlockMemIndex* pmemIndex, vDisconnect)
    {
        if (pmemIndex->pprev)
        {
            pmemIndex->pprev->pnext = NULL;
        }
        int nHeight = GetMemIndexHeight("Reorganize", pmemIndex, &txdb);
        mapBlockLookup.erase(nHeight);
    }

    // Ensure that block previous to the first is itself properly connected
    // before connecting to this.
    const CBlockMemIndex* pmemIndexTop = vConnect.empty() ? NULL : vConnect[0];
    if (pmemIndexTop &&
        pmemIndexTop->pprev &&
        pmemIndexTop->pprev->pprev &&
        pmemIndexTop->pprev->pprev->pnext != pmemIndexTop->pprev)
    {
        return error("Reorganize(): "
                         "previous block is not properly connected\n  %s",
                     pmemIndexTop->pprev->pprev->phashBlock->ToString().c_str());
    }

    // Connect longer branch from bottom up
    BOOST_FOREACH(CBlockMemIndex* pmemIndex, vConnect)
    {
        if (pmemIndex->pprev)
        {
            pmemIndex->pprev->pnext = pmemIndex;
        }
        int nHeight = GetMemIndexHeight("Reorganize", pmemIndex, &txdb);
        mapBlockLookup[nHeight] = pmemIndex;
    }

    // Resurrect memory transactions that were in the disconnected branch
    BOOST_FOREACH(CTransaction& tx, vResurrect)
    {
        tx.AcceptToMemoryPool(txdb, false);
    }

    // Delete redundant memory transactions that are in the connected branch
    BOOST_FOREACH(CTransaction& tx, vDelete)
    {
        mempool.remove(tx);
    }

    printf("REORGANIZE: done\n");

    return true;
}

// Called from inside SetBestChain: attaches a block to the new best chain
// being built
bool CBlock::SetBestChainInner(CTxDB& txdb,
                               CBlockMemIndex* pmemIndexNew,
                               QPRegistry* pregistryTemp)
{
    uint256 hash = GetHash();

    // Adding to current best branch
    bool fConnected = ConnectBlock(txdb, pmemIndexNew, pregistryTemp);
    if (!fConnected || !txdb.WriteHashBestChain(hash))
    {
        txdb.TxnAbort();
        if (!fConnected)
        {
            BlockCopyFailed(pmemIndexNew, this);
        }
        InvalidChainFound(txdb, pmemIndexNew);
        return false;
    }

    if (!txdb.TxnCommit())
    {
        return error("SetBestChainInner() : TxnCommit failed");
    }

    // ensure that previous block is itself properly connected before
    // connecting to this
    if (pmemIndexNew->pprev && pmemIndexNew->pprev->pprev &&
        (pmemIndexNew->pprev->pprev->pnext != pmemIndexNew->pprev))
    {
        return error(
            "SetBestChainInner(): "
            "previous block is not properly connected\n  %s",
            pmemIndexNew->pprev->pprev->phashBlock->ToString().c_str());
    }

    // Add to current best branch
    pmemIndexNew->pprev->pnext = pmemIndexNew;
    int nHeight = GetMemIndexHeight("CBlock::SetBestChainInner",
                                    pmemIndexNew,
                                    &txdb);
    mapBlockLookup[nHeight] = pmemIndexNew;

    // Delete redundant memory transactions
    BOOST_FOREACH (CTransaction& tx, vtx)
    {
        mempool.remove(tx);
    }

    return true;
}

bool CBlock::SetBestChain(CTxDB& txdb,
                          CBlockMemIndex *pmemIndexNewBest,
                          QPRegistry *pregistryTemp,
                          bool &fReorganizedRet)
{
    static const uint256 GENESIS_HASH = fTestNet ?
                             chainParams.hashGenesisBlockTestNet :
                             hashGenesisBlock;

    pmemIndexConnectFailed = NULL;

    if (pmemIndexNewBest == nullptr)
    {
        return error("SetBestChain(): TSNH pmemIndexNewBest is null");
    }

    CDiskBlockIndex diskIndexNewBest;
    ReadDiskBlockIndex("SetBestChain",
                       pmemIndexNewBest,
                       diskIndexNewBest,
                       &txdb);

    fReorganizedRet = false;
    uint256 hash = GetHash();

    if (!txdb.TxnBegin())
    {
        return error("SetBestChain() : TxnBegin failed");
    }

    if ((pmemIndexGenesisBlock == NULL) && (hash == GENESIS_HASH))
    {
        txdb.WriteHashBestChain(hash);
        if (!txdb.TxnCommit())
        {
            return error("SetBestChain() : TxnCommit failed");
        }
        pmemIndexGenesisBlock = pmemIndexNewBest;
        delete pindexGenesisBlock;
        pindexGenesisBlock = new CBlockIndex(diskIndexNewBest);
    }
    else if (hashPrevBlock == hashBestChain)
    {
        if (!SetBestChainInner(txdb, pmemIndexNewBest, pregistryTemp))
        {
            return error("SetBestChain() : SetBestChainInner failed");
        }
        // update working diskIndexNewBest for connected block
        ReadDiskBlockIndex("SetBestChain",
                           pmemIndexNewBest,
                           diskIndexNewBest,
                           &txdb);
    }
    else
    {
        /**********************************************************************
         * REORGANIZE
         **********************************************************************/
        // the first block in the new chain that will cause it to become the
        // new best chain
        CBlockMemIndex* pmemIndexIntermediate = pmemIndexNewBest;

        // list of blocks that need to be connected afterwards
        vector<CBlockMemIndex*> vpmemIndexSecondary;

        // Reorganize is costly in terms of db load, as it works in a single db
        // transaction. Try to limit how much needs to be done inside
        while (pmemIndexIntermediate->pprev &&
               (GetMemIndexChainTrust("SetBestChain",
                                      pmemIndexIntermediate->pprev,
                                      &txdb) > pindexBest->bnChainTrust))
        {
            vpmemIndexSecondary.push_back(pmemIndexIntermediate);
            pmemIndexIntermediate = pmemIndexIntermediate->pprev;
        }

        if (!vpmemIndexSecondary.empty())
        {
            printf("Queued %" PRIszu " reconnects\n",
                   vpmemIndexSecondary.size());
        }

        // Switch to new best branch
        // pindexReplay is the oldest block needed for replay
        CBlockMemIndex* pmemIndexReplay = pmemIndexIntermediate;
        if (!Reorganize(txdb, pmemIndexIntermediate, pmemIndexReplay))
        {
            txdb.TxnAbort();
            InvalidChainFound(txdb, pmemIndexNewBest);
            return error("SetBestChain() : Reorganize failed");
        }

        AUTO_PTR<QPRegistry> pregistryTempTemp(new QPRegistry());
        if (!pregistryTempTemp.get())
        {
            return error(
                "SetBestChain() : creating temp temp registry failed");
        }

        // FIXME: this could use refactoring with RewindRegistry

        GetRegistrySnapshot(txdb,
                            GetMemIndexHeight("SetBestChain",
                                              pmemIndexReplay,
                                              &txdb),
                            pregistryTempTemp.get());

        // 1. load snapshot of registry preceding pmemIndexReplay->nHeight
        // 2. make new pmemIndex = pmemIndexReplay
        // 3. roll this back to the snapshotblock+1
        // 4. replay registry from snapshot+1 to vpmemIndexSecondary.back()-1
        // (earliest)

        if (vpmemIndexSecondary.empty())
        {
            // No blocks queued to reconnect, so just replay the registry.
            uint256 blockHash = pregistryTempTemp->GetBlockHash();
            CBlockMemIndex* pmemIndexCurrent = mapBlockIndex[blockHash];
            while (pmemIndexCurrent->pnext != NULL)
            {
                pmemIndexCurrent = pmemIndexCurrent->pnext;
                CDiskBlockIndex diskIndexCurrent;
                ReadDiskBlockIndex("SetBestChain",
                                   pmemIndexCurrent,
                                   diskIndexCurrent,
                                   &txdb);
                pregistryTempTemp->UpdateOnNewBlock(&diskIndexCurrent,
                                                    QPRegistry::ALL_SNAPS,
                                                    true);
                if ((pmemIndexCurrent->pnext != NULL) &&
                    (!(pmemIndexCurrent->pnext->IsInMainChain() ||
                       // pmemIndexNewBest is not yet in the main chain
                       (pmemIndexCurrent->pnext == pmemIndexNewBest))))
                {
                    break;
                }
            }
        }
        else
        {
            // Replay the registry to catch it up with the queued reconnects.
            uint256 blockHash = pregistryTempTemp->GetBlockHash();
            CBlockMemIndex* pmemIndexCurrent = mapBlockIndex[blockHash];
            // note vpmemIndexSecondary is descending block height
            while (pmemIndexCurrent != vpmemIndexSecondary.back()->pprev)
            {
                if (pmemIndexCurrent->pnext == NULL)
                {
                    break;
                }
                pmemIndexCurrent = pmemIndexCurrent->pnext;
                CDiskBlockIndex diskIndexCurrent;
                ReadDiskBlockIndex("SetBestChain",
                                   pmemIndexCurrent,
                                   diskIndexCurrent,
                                   &txdb);
                pregistryTempTemp->UpdateOnNewBlock(&diskIndexCurrent,
                                                    QPRegistry::ALL_SNAPS,
                                                    true);
            }
            if (pmemIndexCurrent != vpmemIndexSecondary.back()->pprev)
            {
                return error(
                    "SetBestChain() : block mem index not found for replay");
            }
        }

        // Connect the queued blocks from lowest to highest.
        BOOST_REVERSE_FOREACH(CBlockMemIndex* pmemIndex, vpmemIndexSecondary)
        {
            CBlock block;
            if (!block.ReadFromDisk(pmemIndex))
            {
                BlockCopyFailed(pmemIndex);
                printf("SetBestChain() : ReadFromDisk failed\n");
                break;
            }
            if (!txdb.TxnBegin())
            {
                printf("SetBestChain() : TxnBegin 2 failed\n");
                break;
            }
            // Errors now are not fatal.
            // We still did a reorganisation to a new chain in a valid way.
            // However, we did not reconnect all the way to pmemIndexNewBest,
            // so we simply set pmemIndexNewBest to the highest reconnect.
            if (!block.SetBestChainInner(txdb,
                                         pmemIndex,
                                         pregistryTempTemp.get()))
            {
                // All elements of vpmemIndexSecondary have non-null pprevs.
                pmemIndexNewBest = pmemIndex->pprev;
                ReadDiskBlockIndex("SetBestChain",
                                   pmemIndexNewBest,
                                   diskIndexNewBest,
                                   &txdb);
                hash = pmemIndexNewBest->GetBlockHash();
                break;
            }
            CDiskBlockIndex diskIndex;
            ReadDiskBlockIndex("SetBestChain",
                               pmemIndex,
                               diskIndex,
                               &txdb);
            pregistryTempTemp->UpdateOnNewBlock(&diskIndex,
                                                QPRegistry::ALL_SNAPS,
                                                true);
        }

        // copy rather than assign to retain mutexes, etc.
        bool fExitReplay = !pregistryTemp->IsInReplayMode();
        pregistryTemp->Copy(pregistryTempTemp.get());
        if (fExitReplay)
        {
            pregistryTemp->ExitReplayMode();
        }
        fReorganizedRet = true;
    }

    // Update best block in wallet (so we can detect restored wallets).
    // Initial block download (bootstrap) will add transactions
    //    to the wallet. We update the wallet's best block every
    //    10,000 blocks so that if the bootstrap terminates
    //    unexpectedly, no more than 10,000 blocks will be
    //    rescanned on next start.
    bool fIsInitialDownload = IsInitialBlockDownload();
    if (!fIsInitialDownload ||
        ((diskIndexNewBest.nHeight > 1) &&
         (diskIndexNewBest.nHeight % 10000) == 0))
    {
        const CBlockLocator locator(pmemIndexNewBest);
        ::SetBestChain(locator);
    }

    // New best block
    delete pindexBest;
    pindexBest = new CBlockIndex(diskIndexNewBest);
    pmemIndexBest = pmemIndexNewBest;
    hashBestChain = hash;
    nBestHeight = pindexBest->nHeight;
    bnBestChainTrust = pindexBest->bnChainTrust;
    nTimeBestReceived = GetTime();
    nTransactionsUpdated++;

    printf("SetBestChain: new best=%s\n"
              "    height=%d staker=%s-%u trust=%s time=%" PRIu64 " (%s)\n",
           hashBestChain.ToString().c_str(),
           nBestHeight,
           pregistryTemp->GetAliasForID(pindexBest->nStakerID).c_str(),
           pindexBest->nStakerID,
           bnBestChainTrust.ToString().c_str(),
           pindexBest->GetBlockTime(),
           DateTimeStrFormat("%x %H:%M:%S", pindexBest->GetBlockTime()).c_str());

    bool fUseSyncCheckpoints = !GetBoolArg("-nosynccheckpoints", true);
    if (fUseSyncCheckpoints)
    {
        printf("Stake checkpoint: %x\n", pindexBest->nStakeModifierChecksum);
    }

    // Check the version of the last 100 blocks to see if we need to upgrade:
    if (!fIsInitialDownload)
    {
        int nUpgraded = 0;
        const CBlockMemIndex* pmemIndex = pmemIndexBest;
        for (int i = 0; i < 100 && pmemIndex != NULL; i++)
        {
            if (GetMemIndexVersion("SetBestChain", pmemIndex, &txdb) >
                CBlock::CURRENT_VERSION)
            {
                ++nUpgraded;
            }
            pmemIndex = pmemIndex->pprev;
        }
        if (nUpgraded > 0)
        {
            printf("SetBestChain: %d of last 100 blocks above version %d\n",
                   nUpgraded, CBlock::CURRENT_VERSION);
        }
        if (nUpgraded > 100/2)
        {
            // strMiscWarning is read by GetWarnings(), called by Qt and
            // the JSON-RPC code to warn the user:
            strMiscWarning = _("Warning: This version is obsolete, upgrade required!");
        }
    }

    string strCmd = GetArg("-blocknotify", "");

    if (!fIsInitialDownload && !strCmd.empty())
    {
        boost::replace_all(strCmd, "%s", hashBestChain.GetHex());
        boost::thread t(runCommand, strCmd); // thread runs free
    }

    return true;
}

bool CBlock::SetBestChain(CTxDB& txdb, CBlockMemIndex* pmemIndexNew)
{
    AUTO_PTR<QPRegistry> pregistryTemp(new QPRegistry(pregistryMain));
    if (!pregistryTemp.get())
    {
        return error("SetBestChain() : creating new temp registry failed");
    }
    bool fReorganized;
    return SetBestChain(txdb, pmemIndexNew, pregistryTemp.get(), fReorganized);
}


// ppcoin: total coin age spent in transaction, in the unit of coin-days.
// Only those coins meeting minimum age requirement counts. As those
// transactions not in main chain are not currently indexed so we
// might not find out about their coin age. Older transactions are
// guaranteed to be in main chain by sync-checkpoint. This rule is
// introduced to help nodes establish a consistent view of the coin
// age (trust score) of competing branches.
bool CTransaction::GetCoinAge(CTxDB& txdb, unsigned int nBlockTime, uint64_t& nCoinAge) const
{
    CBigNum bnCentSecond = 0;  // coin age in the unit of cent-seconds
    nCoinAge = 0;

    CBigNum bnSeconds ; // age of coins (not coin age)

    if (IsCoinBase())
    {
        return true;
    }

    unsigned int nTxTime = HasTimestamp() ? GetTxTime() : nBlockTime;

    BOOST_FOREACH(const CTxIn& txin, vin)
    {
        // First try finding the previous transaction in database
        CTransaction txPrev;
        CTxIndex txindex;
        if (!txPrev.ReadFromDisk(txdb, txin.prevout, txindex))
        {
            continue;  // previous transaction not in main chain
        }
        // Read block header
        CBlock block;
        if (!block.ReadFromDisk(txindex.pos.nFile, txindex.pos.nBlockPos, false))
        {
            return false; // unable to read block of previous transaction
        }
        unsigned int nBlockTime = block.GetBlockTime();
        unsigned int nTxPrevTime = txPrev.HasTimestamp() ?
                                            txPrev.GetTxTime() : nBlockTime;
        if (nTxTime < nTxPrevTime)
        {
            return false;  // Transaction timestamp violation
        }

        if (nBlockTime + nStakeMinAge > nTxTime)
        {
            // only count coins meeting min age requirement
            continue;
        }

        int64_t nValueIn = txPrev.vout[txin.prevout.n].nValue;
        bnSeconds = min(CBigNum(nTxTime - nTxPrevTime),
                        chainParams.MAX_COIN_SECONDS);
        bnCentSecond += CBigNum(nValueIn) * bnSeconds / CENT;

        if (fDebug && GetBoolArg("-printcoinage"))
            printf("coin age nValueIn=%" PRId64 " nTimeDiff=%d bnCentSecond=%s\n",
                    nValueIn, nTxTime - nTxPrevTime, bnCentSecond.ToString().c_str());
    }


    CBigNum bnCoinDay = bnCentSecond * CENT / COIN / (24 * 60 * 60);
    if (fDebug && GetBoolArg("-printcoinage"))
        printf("coin age bnCoinDay=%s\n", bnCoinDay.ToString().c_str());
    nCoinAge = bnCoinDay.getuint64();
    return true;
}

// ppcoin: total coin age spent in block, in the unit of coin-days.
bool CBlock::GetCoinAge(uint64_t& nCoinAge) const
{
    nCoinAge = 0;

    CTxDB txdb("r");
    BOOST_FOREACH(const CTransaction& tx, vtx)
    {
        uint64_t nTxCoinAge;
        if (tx.GetCoinAge(txdb, nTime, nTxCoinAge))
        {
            nCoinAge += nTxCoinAge;
        }
        else
        {
            return false;
        }
    }

    if (nCoinAge == 0) // block coin age minimum 1 coin-day
        nCoinAge = 1;
    if (fDebug && GetBoolArg("-printcoinage"))
        printf("block coin age total nCoinDays=%" PRId64 "\n", nCoinAge);
    return true;
}

// Undoes the changes AddToBlockIndex() made to the index for a block that
// could not be added to the chain. If the block was in the index before
// (pindexOld is not null), then it gets back its old entry.
static void RevertBlockIndex(CBlockMemIndex* pmemIndex,
                             CDiskBlockIndex* pindexOld)
{
    const uint256 hash = pmemIndex->GetBlockHash();
    if (pindexOld)
    {
        pmemIndex->nFile = pindexOld->nFile;
        pmemIndex->nBlockPos = pindexOld->nBlockPos;
        WriteDiskBlockIndex("RevertBlockIndex", pmemIndex, *pindexOld);
        return;
    }
    CDiskBlockIndex diskIndex;
    ReadDiskBlockIndex("RevertBlockIndex", pmemIndex, diskIndex);
    if (diskIndex.IsProofOfStake())
    {
        setStakeSeen.erase(
            make_pair(diskIndex.prevoutStake, diskIndex.nStakeTime));
    }
    EraseDiskBlockIndex(hash);
    setBlocksWanted.erase(hash);
    if (pmemIndexConnectFailed == pmemIndex)
    {
        pmemIndexConnectFailed = NULL;
    }
    // Nothing refers to the block yet, as it was only just added.
    mapBlockIndex.erase(hash);
    delete pmemIndex;
}

bool CBlock::AddToBlockIndex(unsigned int nFile,
                             unsigned int nBlockPos,
                             const uint256& hashProof,
                             QPRegistry *pregistryTemp)
{
    // Check for duplicate
    uint256 hash = GetHash();
    if (fDebug)
    {
        printf("AddToBlockIndex(): adding\n  %s\n", hash.ToString().c_str());
    }

    CBlockMemIndex* pmemIndexOld = NULL;
    AUTO_PTR<CDiskBlockIndex> pdiskIndexOld;
    CMapBlockIndex::iterator miOld = mapBlockIndex.find(hash);
    if (miOld != mapBlockIndex.end())
    {
        pmemIndexOld = miOld->second;
        if (!CanReplaceBlockCopy(pmemIndexOld))
        {
            return error("AddToBlockIndex() already exists:\n  %s",
                         hash.ToString().c_str());
        }
        pdiskIndexOld.reset(new CDiskBlockIndex());
        ReadDiskBlockIndex("AddToBlockIndex", pmemIndexOld, *pdiskIndexOld);
    }

    CBlockIndex indexNew(nFile, nBlockPos, *this);
    indexNew.phashBlock = &hash;
    CMapBlockIndex::iterator miPrev = mapBlockIndex.find(hashPrevBlock);
    CDiskBlockIndex diskIndexPrev;
    if (miPrev != mapBlockIndex.end())
    {
        // prev is known, get height
        CBlockMemIndex* pmemIndexPrev = (*miPrev).second;
        indexNew.pprev = pmemIndexPrev;
        ReadDiskBlockIndex("AddToBlockIndex",
                           pmemIndexPrev,
                           diskIndexPrev);
        indexNew.nHeight = diskIndexPrev.nHeight + 1;
    }
    else if (fDebug)
    {
        printf("AddToBlockIndex(): prev is not known\n");
    }

    // ppcoin: compute chain trust score
    indexNew.bnChainTrust = (indexNew.pprev ? diskIndexPrev.bnChainTrust : 0) +
                               indexNew.GetBlockTrust(pregistryTemp);


    // ppcoin: compute stake entropy bit for stake modifier
    if (!indexNew.SetStakeEntropyBit(GetStakeEntropyBit(indexNew.nHeight)))
    {
        return error("AddToBlockIndex() : SetStakeEntropyBit() failed");
    }

    // Record proof hash value
    if (indexNew.IsProofOfStake())
    {
         indexNew.hashProofOfStake = hashProof;
    }
    // ppcoin: compute stake modifier
    // Only the validation of PoS blocks uses the modifier, so it stays 0 for
    // qPoS blocks. Computing it takes tens of thousands of database reads,
    // which would delay the first block after every modifier interval.
    uint64_t nStakeModifier = 0;
    bool fGeneratedStakeModifier = false;
    if ((GetFork(indexNew.nHeight) < XST_FORKQPOS) &&
        (!ComputeNextStakeModifier(indexNew.pprev,
                                   nStakeModifier,
                                   fGeneratedStakeModifier)))
    {
        return error("AddToBlockIndex() : ComputeNextStakeModifier() failed");
    }

    indexNew.SetStakeModifier(nStakeModifier, fGeneratedStakeModifier);
    indexNew.nStakeModifierChecksum = GetStakeModifierChecksum(&indexNew);

    if (!CheckStakeModifierCheckpoints(indexNew.nHeight,
                                       indexNew.nStakeModifierChecksum))
    {
        return error("AddToBlockIndex() : Rejected by stake modifier "
                     "checkpoint height=%d, modifier=0x%016" PRIx64,
                     indexNew.nHeight, nStakeModifier);
    }

    indexNew.nPicoPower = pregistryTemp->GetPicoPower();

    // Add to mapBlockIndex
    CBlockMemIndex* pmemIndexNew;
    if (pmemIndexOld)
    {
        // Keep the entry, because other blocks may point to it.
        // It only gets the position of the new copy.
        pmemIndexNew = pmemIndexOld;
        pmemIndexNew->nFile = nFile;
        pmemIndexNew->nBlockPos = nBlockPos;
        setBlocksWanted.erase(hash);
    }
    else
    {
        pmemIndexNew = new CBlockMemIndex(&indexNew);
        CMapBlockIndex::iterator
            mi = mapBlockIndex.insert(make_pair(hash, pmemIndexNew)).first;
        pmemIndexNew->phashBlock = &((*mi).first);
    }
    indexNew.phashBlock = pmemIndexNew->phashBlock;

    if (indexNew.IsProofOfStake())
    {
        setStakeSeen.insert(
            make_pair(indexNew.prevoutStake, indexNew.nStakeTime));
    }

    // Write to txdb
    CTxDB txdb;
    if (!txdb.TxnBegin())
    {
        return error("AddToBlockIndex(): could not begin db transaction");
    }

    CDiskBlockIndex diskIndexNew(&indexNew);
    WriteDiskBlockIndex("AddToBlockIndex",
                        pmemIndexNew,
                        diskIndexNew,
                        &txdb);

    if (!txdb.TxnCommit())
    {
        return error("AddToBlockIndex(): could not commit db transaction");
    }

    // New best
    if (indexNew.bnChainTrust > bnBestChainTrust)
    {
        AUTO_PTR<QPRegistry> pregistryTempTemp(new QPRegistry(pregistryTemp));
        if (!pregistryTempTemp.get())
        {
            return error("AddToBlockIndex() : creating temp temp registry failed");
        }
        pregistryTempTemp->CheckSynced();
        int nSnapType = IsInitialBlockDownload() ? QPRegistry::SPARSE_SNAPS :
                                                   QPRegistry::ALL_SNAPS;
        if (!pregistryTempTemp->UpdateOnNewBlock(&diskIndexNew,
                                                 nSnapType,
                                                 fDebugQPoS,
                                                 true))
        {
            RevertBlockIndex(pmemIndexNew, pdiskIndexOld.get());
            return error("AddToBlockIndex() : registry couldn't update new block\n    %s",
                         hash.ToString().c_str());
        }

        bool fReorganized;
        if (!SetBestChain(txdb, pmemIndexNew, pregistryTemp, fReorganized))
        {
            printf("AddToBlockIndex() : could not set best chain with block\n");
            // If this copy of the block is what failed, then forget it.
            // Otherwise a good copy would be taken as already known.
            if (pmemIndexConnectFailed == pmemIndexNew)
            {
                RevertBlockIndex(pmemIndexNew, pdiskIndexOld.get());
            }
            return false;
        }


        // The above update on new block should not be applied to the temp registry
        //   if set best chain reorganized, orphaning the new block.
        if (!fReorganized)
        {
            bool fExitReplay = !pregistryTemp->IsInReplayMode();
            pregistryTemp->Copy(pregistryTempTemp.get());
            if (fExitReplay)
            {
                pregistryTemp->ExitReplayMode();
            }
        }
    }
    else
    {
        // need to update the temp registry just to check
        pregistryTemp->CheckSynced();
        int nSnapType = IsInitialBlockDownload() ? QPRegistry::SPARSE_SNAPS :
                                                   QPRegistry::ALL_SNAPS;
        if (!pregistryTemp->UpdateOnNewBlock(&diskIndexNew,
                                             nSnapType,
                                             fDebugQPoS,
                                             true))
        {
            RevertBlockIndex(pmemIndexNew, pdiskIndexOld.get());
            return error("AddToBlockIndex() : registry couldn't update new block\n    %s",
                         hash.ToString().c_str());
        }
    }

    if ((pmemIndexNew == pmemIndexBest) && !IsQuantumProofOfStake())
    {
        // Notify UI to display prev block's coinbase if it was ours
        static uint256 hashPrevBestCoinBase;
        UpdatedTransaction(hashPrevBestCoinBase);
        if (vtx.size() > 0)
        {
            hashPrevBestCoinBase = vtx[0].GetHash();
        }
    }

    uiInterface.NotifyBlocksChanged();
    return true;
}


bool CBlock::CheckBlock(QPRegistry *pregistryTemp,
                        vector<QPTxDetails> &vDeetsRet,
                        CBlockMemIndex* pmemIndexPrev,
                        bool fCheckPOW,
                        bool fCheckMerkleRoot,
                        bool fCheckSig,
                        bool fCheckQPoS) const
{
    CDiskBlockIndex diskIndexPrev;
    ReadDiskBlockIndex("CheckBlock", pmemIndexPrev, diskIndexPrev);

    int nThisHeight = diskIndexPrev.nHeight + 1;
    int nFork = GetFork(nThisHeight);
    int nBlockFork = GetFork(nHeight);

    uint256 hashBlock(GetHash());

    // These are checks that are independent of context
    // that can be verified before saving an orphan block.

    // Size limits (note qPoS allows empty blocks)
    if (((nBlockFork < XST_FORKQPOS) && vtx.empty()) ||
        (vtx.size() > chainParams.MAX_BLOCK_SIZE) ||
        (::GetSerializeSize(*this, SER_NETWORK, PROTOCOL_VERSION) >
                                                   chainParams.MAX_BLOCK_SIZE))
    {
        return DoS(100, error("CheckBlock() : size limits failed at height %d", nThisHeight));
    }

    // Check proof of work matches claimed amount
    if (fCheckPOW && IsProofOfWork() && !CheckProofOfWork(hashBlock, nBits))
    {
        return DoS(50, error("CheckBlock() : proof of work failed"));
    }

    // Check block timestamp
    bool fSigChecked = false;
    if ((nBlockFork >= XST_FORKQPOS) && fCheckQPoS)
    {
        // Check everything that doesn't need the registry clock before
        // advancing it to the time of the block. The delegate key does not
        // depend on the clock.
        if (!IsQuantumProofOfStake())
        {
            return DoS(100, error("CheckBlock() : block must be qPoS"));
        }
        if (fCheckSig)
        {
            if (!CheckBlockSignature(pregistryTemp))
            {
                return DoS(100, error("CheckBlock() : "
                                      "bad qPoS block signature"));
            }
            fSigChecked = true;
        }
        if (!pregistryTemp->IsInReplayMode())
        {
            // TimestampIsValid() has the same test, but it comes too late
            // to spare the registry from walking to a time in the future.
            if (GetBlockTime() > GetAdjustedTime())
            {
                return error("CheckBlock() : qPoS block timestamp in future");
            }
            if (!pregistryTemp->UpdateOnNewTime(nTime,
                                                pindexBest,
                                                QPRegistry::NO_SNAPS,
                                                fDebugQPoS))
            {
                return error("CheckBlock() : could not update registry time");
            }
            if (!pregistryTemp->TimestampIsValid(nStakerID, nTime))
            {
                printf("CheckBlock(): now=%" PRId64 ", "
                         "hash=%s\n    height=%d, staker=%u, "
                         "timestamp=%d, round=%u, seed=%u, "
                         "queue_start=%u\n    "
                         "slot=%u, current window=(%u, %u)\n",
                       GetAdjustedTime(),
                       hashBlock.ToString().c_str(),
                       nHeight, nStakerID, nTime,
                       pregistryTemp->GetRound(),
                       pregistryTemp->GetRoundSeed(),
                       pregistryTemp->GetQueueMinTime(),
                       pregistryTemp->GetCurrentSlot(),
                       pregistryTemp->GetCurrentSlotStart(),
                       pregistryTemp->GetCurrentSlotEnd());
                return error("CheckBlock() : timestamp is invalid for staker");
            }
        }
    }
    else if (nFork >= XST_FORK005)
    {
        if (GetBlockTime() > FutureDrift(GetAdjustedTime()))
        {
            return error("CheckBlock() : block timestamp too far in the future");
        }
    }
    else
    {
        if (GetBlockTime() > (GetAdjustedTime() + chainParams.nMaxClockDrift))
        {
            return error("CheckBlock() : block timestamp too far in the future");
        }
    }

    if (nBlockFork >= XST_FORKQPOS)
    {
        if (!vtx.empty())
        {
            for (unsigned int i = 0; i < vtx.size(); i++)
            {
                if (vtx[i].IsCoinBase() || vtx[i].IsCoinStake())
                {
                    return DoS(100, error("CheckBlock() : no base/stake allowed"));
                }
            }
        }
        if (!IsQuantumProofOfStake())
        {
            return DoS(100, error("CheckBlock() : block must be qPoS"));
        }
    }
    else
    {
        // First transaction must be coinbase, the rest must not be
        if (!vtx[0].IsCoinBase())
        {
            return DoS(100, error("CheckBlock() : first tx is not coinbase"));
        }
        for (unsigned int i = 1; i < vtx.size(); i++)
        {
            if (vtx[i].IsCoinBase())
            {
                return DoS(100, error("CheckBlock() : more than one coinbase"));
            }
        }
    }

    // Check coinbase timestamp
    if ((nFork < XST_FORK005) && (nBlockFork < XST_FORKQPOS))
    {
        // prior to XST_FORK006 CTransactions have timestamps
        if (GetBlockTime() > (int64_t)vtx[0].GetTxTime() + chainParams.nMaxClockDrift)
        {
            return DoS(50, error("CheckBlock() : coinbase timestamp is too early"));
        }
    }
    // exclude pow because
    //    (1) testnet usually has too few miners to stay in future drift
    //    (2) main net mining is done, so there is no need to check drift,
    //        and also the future drift was much more at the time
    // this probably should be fixed "the right way" one day
    else
    {
        if (!vtx.empty())
        {
            if (vtx[0].HasTimestamp() && !IsProofOfWork())
            {
                if (GetBlockTime() > FutureDrift((int64_t)vtx[0].GetTxTime()))
                {
                    return DoS(50, error("CheckBlock() : coinbase timestamp: %" PRId64 " + 15 sec, "
                                     "is too early for block: %" PRId64,
                                        (int64_t)vtx[0].GetTxTime(), (int64_t)GetBlockTime()));
                }
            }
        }
    }

    if (IsProofOfStake())
    {
        if (vtx[0].vout.size() != 1 || !vtx[0].vout[0].IsEmpty())
        {
            return DoS(100,
              error("CheckBlock() : coinbase output not empty for proof-of-stake block"));
        }
        // Second transaction must be coinstake, the rest must not be
        if (!vtx[1].IsCoinStake())
        {
            return DoS(100, error("CheckBlock() : second tx is not coinstake"));
        }
        for (unsigned int i = 2; i < vtx.size(); i++)
        {
            if (vtx[i].IsCoinStake())
            {
                return DoS(100, error("CheckBlock() : more than one coinstake"));
            }
        }

        // Check coinstake timestamp
        // no check upon XST_FORK006 because tx timestamps eliminated,
        //      effectivly making tx same as block
        if (vtx[1].HasTimestamp() &&
            (!CheckCoinStakeTimestamp(GetBlockTime(), (int64_t)vtx[1].GetTxTime())))
        {
                return DoS(50,
                   error("CheckBlock() : coinstake timestamp violation nTimeBlock=%"
                         PRId64 " nTimeTx=%u", GetBlockTime(), vtx[1].GetTxTime()));
        }

        if ((GetFork(nBestHeight + 1) >= XST_FORK002) && (IsProofOfWork()))
        {
             return DoS(100, error("CheckBlock() : Proof of work (%f XST) at t=%d on or after block %d.\n",
                                   ((double) vtx[0].GetValueOut() / (double) COIN),
                                    (int) nTime,
                                    (int) GetPoWCutoff()));
        }
        if (fCheckSig & !CheckBlockSignature(pregistryTemp))
        {
            return DoS(100, error("CheckBlock() : bad proof-of-stake block signature"));
        }
    }
    if (IsQuantumProofOfStake() && !fSigChecked)
    {
        if (fCheckSig && !CheckBlockSignature(pregistryTemp))
        {
            return DoS(100, error("CheckBlock() : bad qPoS block signature"));
        }
    }

    // Check transactions
    BOOST_FOREACH(const CTransaction& tx, vtx)
    {
        if (!tx.CheckTransaction(nHeight))
        {
            return DoS(tx.nDoS, error("CheckBlock() : CheckTransaction failed"));
        }

        // ppcoin: check transaction timestamp
        // ignore as of XST_FORK006 as tx timestamps are thereupon eliminated
        if (tx.HasTimestamp() && (GetBlockTime() < (int64_t)tx.GetTxTime()))
        {
            return DoS(50, error("CheckBlock() : block timestamp earlier than transaction timestamp"));
        }
    }

    // Check for duplicate txids. This is caught by ConnectInputs(),
    // but catching it earlier avoids a potential DoS attack:
    set<uint256> uniqueTx;
    BOOST_FOREACH(const CTransaction& tx, vtx)
    {
        uniqueTx.insert(tx.GetHash());
    }
    if (uniqueTx.size() != vtx.size())
        return DoS(100, error("CheckBlock() : duplicate transaction"));

    unsigned int nSigOps = 0;
    BOOST_FOREACH(const CTransaction& tx, vtx)
    {
        nSigOps += tx.GetLegacySigOpCount();
    }
    if (nSigOps > chainParams.MAX_BLOCK_SIGOPS)
        return DoS(100, error("CheckBlock() : out-of-bounds SigOpCount"));

    // Check merkle root
    if (fCheckMerkleRoot && hashMerkleRoot != BuildMerkleTree())
        return DoS(100, error("CheckBlock() : hashMerkleRoot mismatch"));

    if (fCheckQPoS)
    {
       /***********************************************************************
        * qPoS checks
        ***********************************************************************/
        // This loop gathers all valid qPoS transactions, keeping their order
        // according to order in CBlock.vtx and order in CTransaction.vout
        // Each tx.vout is looped over and the candidate qPoS transactions
        // gathered, then they are checked within each transaction.
        // Other checks herein include
        //   (1) ensuring the same alias is not attempted
        //       to be registered for two different stakers
        //   (2) setkey operations are not attempted on the same staker in
        //       two different transactions
        //   (3) claims are gathered by public key and the total claim can
        //       not exceed the registry balance for the key
        // Note that any number and any sequence of valid setstate operations
        // are permissible on the block level, even though only one is
        // permitted on the transaction level. On the transaction level,
        // the other important checks are that a setstate tx has only a
        // single input and that the signatory of that input owns the staker.
        CTxDB txdb("r");
        map<string, qpos_purchase> mapPurchases;
        map<unsigned int, vector<qpos_setkey> > mapSetKeys;
        map<CPubKey, vector<qpos_claim> > mapClaims;
        map<unsigned int, vector<qpos_setmeta> > mapSetMetas;
        // holds ordered validated deets that will be applied to registry state
        vDeetsRet.clear();
        BOOST_FOREACH(const CTransaction &tx, vtx)
        {
            vector<QPTxDetails> vDeets;
            MapPrevTx mapInputs;
            // round up candidate qPoS transactions without any validation
            bool fNeedsInputs = tx.GetQPTxDetails(hashBlock, vDeets);
            if (fNeedsInputs)
            {
                // pre-fill mapInputs with prevouts in this (same) block
                for (unsigned int i = 0; i < tx.vin.size(); ++i)
                {
                    uint256 hash = tx.vin[i].prevout.hash;
                    BOOST_FOREACH(const CTransaction &tx2, vtx)
                    {
                        if (tx2 == tx)
                        {
                            // prevouts must be previous in the vtx (?)
                            break;
                        }
                        if (tx2.GetHash() == hash)
                        {
                            mapInputs[hash].second = tx;
                            // only need a dummy CTxIndex to check sig
                            mapInputs[hash].first.vSpent.resize(tx.vout.size());
                            continue;
                        }
                    }
                }
                map<uint256, CTxIndex> mapUnused;
                bool fInvalid = false;
                if (!tx.FetchInputs(txdb, mapUnused,
                                    false, false, mapInputs, fInvalid))
                {
                    // OK to remove from mempool here because the block production
                    //    thread is done with the vecPriority from which the tx came
                    mempool.remove(tx);
                    if (fInvalid)
                    {
                        return DoS(50, error("CheckBlock(): invalid qPoS inputs\n"));
                    }
                    else
                    {
                        // no DoS here because inputs validated elsewhere
                        printf("CheckBlock(): fail fetching qPoS inputs\n");
                        return false;
                    }
                }
            }
            if (!tx.CheckQPoS(pregistryTemp, mapInputs,
                              nTime, vDeets, &diskIndexPrev,
                              mapPurchases, mapSetKeys,
                              mapClaims, mapSetMetas,
                              vDeetsRet))
            {
                // OK to remove from mempool here because the block production
                //    thread is done with the vecPriority from which the tx came
                mempool.remove(tx);
                return error("CheckBlock(): CheckQPoS fail");
            }
        }
        // dry-run to ensure registry can successfully update
        CBlock block = *this;
        AUTO_PTR<CBlockIndex> pindexTempTemp(new CBlockIndex(0, 0, block));
        if (!pindexTempTemp.get())
        {
            return error("CheckBlock(): TSNH create temp block index failed");
        }
        pindexTempTemp->pprev = pmemIndexPrev;
        pindexTempTemp->phashBlock = &hashBlock;
        AUTO_PTR<QPRegistry> pregistryTempTemp(new QPRegistry(pregistryTemp));
        if (!pregistryTempTemp.get())
        {
            return error("CheckBlock(): TSNH create temp*2 registry failed");
        }
        if (!pregistryTempTemp->UpdateOnNewBlock(pindexTempTemp.get(),
                                                 QPRegistry::NO_SNAPS,
                                                 false,
                                                 true))
        {
            return error("CheckBlock(): registry update failed");
        }

        /***   end qPos checks   **********************************************/
    }

    return true;
}



static boost::filesystem::path BlockFilePath(unsigned int nFile);

// Cuts a block that was just written, and that nothing refers to, off the
// end of its block file.
static void RemoveLastBlockFromDisk(unsigned int nFile,
                                    long int nBlockPos,
                                    unsigned int nBlockSize)
{
    // message start and size precede the block, see CBlock::WriteToDisk()
    static const long int nPrefix = sizeof(pchMessageStart) +
                                    sizeof(unsigned int);
    try
    {
        const boost::filesystem::path path = BlockFilePath(nFile);
        if ((nBlockPos < nPrefix) ||
            (boost::filesystem::file_size(path) !=
             (static_cast<uint64_t>(nBlockPos) + nBlockSize)))
        {
            printf("RemoveLastBlockFromDisk() : block is not last in file\n");
            return;
        }
        boost::filesystem::resize_file(path, nBlockPos - nPrefix);
    }
    catch (const boost::filesystem::filesystem_error& e)
    {
        // harmless: it only wastes the space
        printf("RemoveLastBlockFromDisk() : %s\n", e.what());
    }
}

bool CBlock::CheckAgainstRegistry(const QPRegistry* pregistryPrev,
                                  CBlockMemIndex* pmemIndexPrev) const
{
    if (!IsQuantumProofOfStake())
    {
        return DoS(100, error("CheckAgainstRegistry() : block must be qPoS"));
    }
    if (!CheckBlockSignature(pregistryPrev))
    {
        return DoS(100, error("CheckAgainstRegistry() : bad signature"));
    }
    // dry-run on a copy, just as AddToBlockIndex() updates the registry
    uint256 hash = GetHash();
    CBlock block = *this;
    CBlockIndex index(0, 0, block);
    index.pprev = pmemIndexPrev;
    index.phashBlock = &hash;
    AUTO_PTR<QPRegistry> pregistryCopy(new QPRegistry(pregistryPrev));
    pregistryCopy->CheckSynced();
    if (!pregistryCopy->UpdateOnNewBlock(&index,
                                         QPRegistry::NO_SNAPS,
                                         false,
                                         true))
    {
        return error("CheckAgainstRegistry() : registry update failed");
    }
    return true;
}

bool CBlock::AcceptBlock(QPRegistry* pregistryTemp,
                         bool fIsMine,
                         bool fIsBootstrap,
                         bool fFullyChecked)
{
    int nFork = GetFork(nBestHeight + 1);

    // Check for duplicate
    uint256 hash = GetHash();
    CMapBlockIndex::iterator mi = mapBlockIndex.find(hash);
    if ((mi != mapBlockIndex.end()) && !CanReplaceBlockCopy(mi->second))
    {
        return error("AcceptBlock() : block already in mapBlockIndex");
    }

    // Get prev block index
    mi = mapBlockIndex.find(hashPrevBlock);
    if (mi == mapBlockIndex.end())
    {
        return DoS(10, error("AcceptBlock() : prev block not found"));
    }
    CBlockMemIndex* pmemIndexPrev = (*mi).second;
    CDiskBlockIndex diskIndexPrev;
    ReadDiskBlockIndex("AcceptBlock", pmemIndexPrev, diskIndexPrev);

    int nThisHeight = diskIndexPrev.nHeight + 1;

    if (IsProofOfStake() && (nFork >= XST_FORKQPOS))
    {
        return DoS(100,
                   error("AcceptBlock() : No more PoS allowed (height = %d)",
                         nThisHeight));
    }

    if (IsProofOfWork() && (nFork >= XST_FORK002))
    {
        return DoS(100,
                   error("AcceptBlock() : No more PoW allowed (height = %d)",
                         nThisHeight));
    }

    if ((nFork < XST_FORKQPOS) && (nFork >= XST_FORK005))
    {
        if (vtx[0].HasTimestamp())
        {
            // Check coinbase timestamp
            if (GetBlockTime() > FutureDrift((int64_t) vtx[0].GetTxTime()))
            {
                return DoS(
                    50,
                    error("AcceptBlock() : coinbase timestamp is too early"));
            }
        }
        if (vtx[1].HasTimestamp())
        {
            // Check coinstake timestamp
            if (IsProofOfStake() &&
                !CheckCoinStakeTimestamp(GetBlockTime(),
                                         (int64_t) vtx[1].GetTxTime()))
            {
                return DoS(50,
                           error("AcceptBlock() : coinstake timestamp "
                                 "violation nTimeBlock=%" PRId64 " nTimeTx=%u",
                                 GetBlockTime(),
                                 vtx[1].GetTxTime()));
            }
        }
    }

    // Check proof-of-work or proof-of-stake
    if ((nFork < XST_FORKQPOS) &&
        (nBits != GetNextTargetRequired(pmemIndexPrev, IsProofOfStake())))
    {
        return DoS(100,
                   error("AcceptBlock() : incorrect %s",
                         IsProofOfWork() ? "proof-of-work"
                                         : "proof-of-stake"));
    }

    // FIXME: should just move time slot check here (see checkblock)

    CTxDB txdb("r");

    // Check timestamp against prev
    if (nFork >= XST_FORKQPOS)
    {
        if (GetBlockTime() < diskIndexPrev.nTime)
        {
            return error("AcceptBlock() : block's timestamp is earlier than "
                         "prev block");
        }
        if (GetBlockTime() == diskIndexPrev.nTime)
        {
            return error(
                "AcceptBlock() : block's timestamp is same as prev block");
        }
    }
    else if (nFork >= XST_FORK005)
    {
        if ((GetBlockTime() <= diskIndexPrev.GetPastTimeLimit(&txdb)) ||
            (FutureDrift(GetBlockTime()) < diskIndexPrev.GetBlockTime()))
        {
            return error("AcceptBlock() : block's timestamp is too early");
        }
    }
    else if ((GetBlockTime() <= diskIndexPrev.GetMedianTimePast(&txdb)) ||
             ((GetBlockTime() + chainParams.nMaxClockDrift) <
              diskIndexPrev.GetBlockTime()))
    {
        return error("AcceptBlock() : block's timestamp is too early");
    }

    // Check that all transactions are finalized
    BOOST_FOREACH (const CTransaction& tx, vtx)
    {
        if (!tx.IsFinal(nThisHeight, GetBlockTime()))
        {
            return DoS(
                10,
                error("AcceptBlock() : contains a non-final transaction"));
        }
    }

    // Check that the block chain matches the known block chain up to a
    // checkpoint
    if ((nFork < XST_FORKQPOS) &&
        (!Checkpoints::CheckHardened(nThisHeight, hash)))
    {
        return DoS(100,
                   error("AcceptBlock() : rejected by hardened checkpoint "
                         "lock-in at %d",
                         nThisHeight));
    }

    uint256 hashProof;
    // Verify hash target and signature of coinstake tx
    if (IsProofOfStake())
    {
        uint256 targetProofOfStake;
        if (!CheckProofOfStake(vtx[1], nBits, hashProof, nTime))
        {
            printf("WARNING: AcceptBlock(): check proof-of-stake failed for "
                   "block %s\n",
                   hash.ToString().c_str());
            // do not error here as we expect this during initial
            // block download
            return false;
        }
    }
    // PoW is checked in CheckBlock() & qPoS checked by registry
    else
    {
        hashProof = GetHash();
    }


    // ppcoin: check that the block satisfies synchronized checkpoint
    // xst:
    //   1. don't even warn if bootstrapping
    //   2. sync checkpoints are getting phased out, so ignored by default
    if (!(fIsBootstrap || GetBoolArg("-nosynccheckpoints", true)))
    {
        if (!Checkpoints::CheckSync(hash, pmemIndexPrev))
        {
            return error("AcceptBlock() : rejected by synchronized checkpoint");
        }
    }

    // Even on bootstrap, check against a user-defined checkpoint
    //    specified using "-usercheckpoint".
    // This allows a user to sync an ad hoc bootstrap up to a block
    //    known to be good by the user, without worrying that said
    //    bootstrap may not be fully on the best chain.
    // If the height of the new block is at least the height of the
    //    user-checkpoint, and the user-checkpoint is not in the chain,
    //    then the block will get rejected. This ensures that the chain
    //    cannot extend past the user-checkpoint height unless it is the
    //    chain in which the user-checkpoint is found.
    static const string strUserCheckpoint = GetArg("-usercheckpoint", "");
    static const bool fHaveUserCheckpoint = (strUserCheckpoint != "");
    static const user_checkpoint userCheckNull = {"", false, "", 0, -1, -1};
    static const user_checkpoint userCheck = (strUserCheckpoint == "") ?
                                      userCheckNull :
                                      ParseUserCheckpoint(strUserCheckpoint);
    if (fHaveUserCheckpoint)
    {
        if (userCheck.fSuccess)
        {
            if (diskIndexPrev.nHeight < userCheck.expiration)
            {
                if (diskIndexPrev.nHeight >= userCheck.height)
                {
                    if (!Checkpoints::CheckSync(hash, pmemIndexPrev, &userCheck))
                    {
                        return DoS(100,
                                   error("AcceptBlock(): "
                                         "rejected by -usercheckpoint"));
                    }
                }
                else if (nThisHeight ==  userCheck.height)
                {
                    if (hash != userCheck.hash)
                    {
                        return DoS(100,
                                   error("AcceptBlock(): new block "
                                         "rejected by -usercheckpoint"));
                    }
                }
            }
            else
            {
                printf(("AcceptBlock(): WARNING: "
                        "-usercheckpoint expired\n  \"%s\"\n"),
                       strUserCheckpoint.c_str());
            }
        }
        else
        {
            printf(("AcceptBlock(): WARNING: "
                    "malformed -usercheckpoint\n  %s\n    \"%s\"\n"),
                   userCheck.strErrMsg.c_str(),
                   strUserCheckpoint.c_str());
        }
    }

    // Ensure that block height is serialized somwhere
    if (nFork >= XST_FORKQPOS)
    {
        if (nHeight != nThisHeight)
        {
            return DoS(100, error("AcceptBlock() : block height mismatch"));
        }
    }
    else
    {
        // Pre-qPoS: Enforce rule that the coinbase starts with serialized block height
        CScript expect = CScript() << nThisHeight;
        if (!equal(expect.begin(), expect.end(), vtx[0].vin[0].scriptSig.begin()))
        {
            return DoS(100, error("AcceptBlock() : block height mismatch in coinbase"));
        }
    }

    // Blocks beside the best chain, and those that waited for their parent,
    // have only had the checks that don't need the registry. Now that the
    // registry is at the parent, do the rest of what can be done without
    // connecting the block, before anything is stored.
    if (!fFullyChecked && (GetFork(nThisHeight) >= XST_FORKQPOS))
    {
        if (!CheckAgainstRegistry(pregistryTemp, pmemIndexPrev))
        {
            return error("AcceptBlock() : rejected by registry");
        }
    }

    // Write block to history file
    const unsigned int nBlockSize = ::GetSerializeSize(*this,
                                                       SER_DISK,
                                                       CLIENT_VERSION);
    if (!CheckDiskSpace(nBlockSize))
    {
        return error("AcceptBlock() : out of disk space");
    }
    unsigned int nFile = -1;
    long int nBlockPos = 0;
    if (!WriteToDisk(nFile, nBlockPos))
    {
        return error("AcceptBlock() : WriteToDisk failed");
    }

    if (!AddToBlockIndex(nFile, nBlockPos, hashProof, pregistryTemp))
    {
        // Don't let blocks that aren't in the index pile up on disk.
        mi = mapBlockIndex.find(hash);
        if ((mi == mapBlockIndex.end()) ||
            (mi->second->nFile != nFile) ||
            (mi->second->nBlockPos != nBlockPos))
        {
            RemoveLastBlockFromDisk(nFile, nBlockPos, nBlockSize);
        }
        return error("AcceptBlock() : AddToBlockIndex failed");
    }

    // Relay inventory, but
    //    1. don't relay old inventory during initial block download
    //    2. don't relay blocks we produce that should be rolled back
    if (hashBestChain == hash)
    {
        LOCK(cs_vNodes);
        BOOST_FOREACH(CNode* pnode, vNodes)
        {
            if (nBestHeight > (pnode->nStartingHeight - 2000))
            {
                if (fDebugNet)
                {
                    printf("AcceptBlock(): pushing accepted block to %s\n  :%s\n",
                           pnode->addrName.c_str(),
                           hash.ToString().c_str());
                }
                if (!pnode->PushInventory(CInv(MSG_BLOCK, hash)) && fDebugNet)
                {
                    printf("AcceptBlock(): couldn't push accepted block to %s\n  :%s\n",
                           pnode->addrName.c_str(),
                           hash.ToString().c_str());
                }
            }
        }
    }

    // ppcoin: check pending sync-checkpoint
    if (nFork < XST_FORKQPOS)
    {
        Checkpoints::AcceptPendingSyncCheckpoint();
    }

    return true;
}


CBigNum CBlockIndex::GetBlockTrust(const QPRegistry* pregistry) const
{
    if (IsQuantumProofOfStake())
    {
        unsigned int nWeight;
        if (!pregistry->GetStakerWeight(nStakerID, nWeight))
        {
            // set weight to 1 if staker is unknown
            printf("GetBlockTrust(): no such staker %u\n", nStakerID);
            nWeight = 1;
        }
        return CBigNum(nWeight);
    }
    CBigNum bnTarget;
    bnTarget.SetCompact(nBits);
    if (bnTarget <= 0)
    {
        return 0;
    }
    if (IsProofOfStake())
    {
        // Return trust score as usual
        return (CBigNum(1) << 256) / (bnTarget + 1);
    }
    else
    {
        // Calculate work amount for block
        CBigNum bnPoWTrust = (bnProofOfWorkLimit / (bnTarget + 1));
        return bnPoWTrust > 1 ? bnPoWTrust : 1;
    }
}


// Accepts a block that waited for its parent. pregistryTemp is only changed
// if the block is accepted, and is then as of the block (or as of the best
// block if there was a reorganization). pmemIndexDeepestRewind is set to the
// deepest block for which the registry had to be rewound.
static bool AcceptOrphanBlock(CTxDB& txdb,
                              CBlock* pblock,
                              QPRegistry* pregistryTemp,
                              CBlockMemIndex*& pmemIndexDeepestRewind,
                              bool fIsMine,
                              bool fIsBootstrap)
{
    const uint256 hash = pblock->GetHash();

    // Work on a copy, so that the clock of the registry isn't moved by a
    // block that ends up refused.
    AUTO_PTR<QPRegistry> pregistryOrphan(new QPRegistry(pregistryTemp));

    // Ensure that the orphan would be correct top for this chain.
    if (pblock->hashPrevBlock == pregistryOrphan->GetBlockHash())
    {
        if (fDebugQPoS)
        {
            printf("ProcessBlock(): trying next orphan at %d\n   %s\n",
                   pblock->nHeight,
                   hash.ToString().c_str());
        }
    }
    else
    {
        printf("ProcessBlock() rewind registry to accept orphan\n"
               "  %s\n  prev: %s\n",
               hash.ToString().c_str(),
               pblock->hashPrevBlock.ToString().c_str());
        CMapBlockIndex::iterator mi = mapBlockIndex.find(
            pblock->hashPrevBlock);
        if (mi == mapBlockIndex.end())
        {
            return error("ProcessBlock() : TSNH hash prev not in block index");
        }
        CBlockMemIndex* pmemIndexRewind = mi->second;
        CBlockMemIndex* pmemIndexFork;
        CBlockMemIndex* pmemIndexCurrent;
        pregistryOrphan->SetNull();
        if (!RewindRegistry(txdb,
                            pregistryOrphan.get(),
                            pmemIndexRewind,
                            pmemIndexRewind,
                            QPRegistry::NO_SNAPS,
                            pmemIndexFork,
                            pmemIndexCurrent))
        {
            return error("ProcessBlock() : TSNH could not rewind registry");
        }
        if ((pmemIndexDeepestRewind == NULL) ||
            (GetMemIndexHeight("ProcessBlock", pmemIndexRewind, &txdb) <
             GetMemIndexHeight("ProcessBlock", pmemIndexDeepestRewind, &txdb)))
        {
            pmemIndexDeepestRewind = pmemIndexRewind;
        }
    }

    if (!pblock->AcceptBlock(pregistryOrphan.get(), fIsMine, fIsBootstrap))
    {
        return false;
    }
    pregistryTemp->Copy(pregistryOrphan.get());
    return true;
}

bool ProcessBlock(CNode* pfrom,
                  CBlock* pblock,
                  bool& fProcessOK,
                  bool fIsBootstrap,
                  bool fJustCheck,
                  bool fIsMine)
{
    CTxDB txdb("r");

    fProcessOK = true;
    bool fAllowDuplicateStake = (fIsBootstrap &&
                                 GetBoolArg("-permitdirtybootstrap", false));
    // Check for duplicate
    uint256 hash = pblock->GetHash();
    if (hash ==
        (fTestNet ? chainParams.hashGenesisBlockTestNet : hashGenesisBlock))
    {
        // not an error, but return false because it was not processed
        printf("ProcessBlock() : skipping genesis block\n   %s\n",
               hash.ToString().c_str());
        return false;
    }

    // Refuse copies that already failed before doing any work on them.
    if (IsBadBlockCopy(*pblock))
    {
        fProcessOK = false;
        return pblock->DoS(100,
                           error("ProcessBlock() : known invalid block\n  %s",
                                 hash.ToString().c_str()));
    }

    hashAskForCopy = 0;

    if (mapBlockIndex.count(hash))
    {
        CBlockMemIndex* pmemIndex = mapBlockIndex[hash];
        // not an error, but return false because it was not processed
        printf("ProcessBlock() : already have block at %d\n  %s\n",
               GetMemIndexHeight("ProcessBlock", pmemIndex, &txdb),
               hash.ToString().c_str());
        if (CanReplaceBlockCopy(pmemIndex))
        {
            // Either the block index was not properly constructed before
            //    storage, or the stored copy of the block is bad.
            // AddToBlockIndex() replaces the entry.
            printf("    REPROCESSING\n");
        }
        else
        {
            return false;
        }
    }
    if (IsWaitingOrphanBlock(hash))
    {
        // not an error, but return false because it was not processed
        printf("ProcessBlock() : already have block (orphan)\n  %s\n",
               hash.ToString().c_str());
        return false;
    }
    // Its parent arrived, but the block was not picked up then, because the
    // chain could not be switched to the parent at the time.
    EraseOrphanBlock(hash);

    // ppcoin: check proof-of-stake
    // Limited duplicity on stake: prevents block flood attack
    // Duplicate stake allowed only when there is orphan child block
    // xst: or on bootstrap, which happens rarely, and only if
    // the option --permitdirtybootstrap==true
    if (pblock->IsProofOfStake() &&
        setStakeSeen.count(pblock->GetProofOfStake()) &&
        !mapOrphanBlocksByPrev.count(hash) &&
        !Checkpoints::WantedByPendingSyncCheckpoint(hash) &&
        !fAllowDuplicateStake)
    {
        fProcessOK = false;
        return error(
            "ProcessBlock() : duplicate proof-of-stake (%s, %d) for block %s",
            pblock->GetProofOfStake().first.ToString().c_str(),
            pblock->GetProofOfStake().second,
            hash.ToString().c_str());
    }

    CBlockLocator locator;
    int nHeight = GetMemIndexHeight("ProcessBlock",
                                    locator.GetBlockIndex(),
                                    &txdb);

    // Preliminary checks

    // Why make a temp registry?
    // The registry clock is basically a Lamport clock, where advance
    // of the local timestamp beyond the network event requires a local
    // event (block production). To validate new blocks, the registry
    // clock needs to advance to the network event (block) timestamp,
    // as blocks are the only sources of time. However, care must be
    // taken not to advance the timestamp just to check a block because
    // that would make it easy for an attacker to advance its peers'
    // clocks with a block that is not fully validated. Therefore, a temp
    // registry must be used to be advanced by the block then check the
    // block. If the block is valid using this registry, then the local
    // clock can be advanced when the block is added to the growing chain.
    AUTO_PTR<QPRegistry> pregistryTemp(new QPRegistry(pregistryMain));
    if (!pregistryTemp.get())
    {
        fProcessOK = false;
        return error("ProcessBlock() : creating temp registry failed");
    }
    bool fCheckOK;
    if (fJustCheck)
    {
        printf("ProcessBlock(): just checking block\n");
        vector<QPTxDetails> vDeets;
        fCheckOK = pblock->CheckBlock(pregistryTemp.get(),
                                      vDeets,
                                      pmemIndexBest,
                                      true,
                                      true,
                                      false,
                                      false);
    }
    else
    {
        if (fDebug)
        {
            printf("ProcessBlock(): fully checking block\n");
        }
        vector<QPTxDetails> vDeets;
        fCheckOK = pblock->CheckBlock(pregistryTemp.get(),
                                      vDeets,
                                      pmemIndexBest);
    }

    if (!fCheckOK)
    {
        fProcessOK = false;
        return error("ProcessBlock() : CheckBlock FAILED");
    }

    // no more proof of work
    if (pblock->IsProofOfWork() && (GetFork(nHeight) >= XST_FORK002))
    {
        if (pfrom)
        {
              pfrom->Misbehaving(100);
        }
        fProcessOK = false;
        return error("Proof-of-work on or after block %d.\n", GetPoWCutoff());
    }

    // no more proof of stake
    if (pblock->IsProofOfStake() && (GetFork(nHeight) >= XST_FORKQPOS))
    {
        if (pfrom)
        {
              pfrom->Misbehaving(100);
        }
        fProcessOK = false;
        return error("Proof-of-stake on or after block %d.\n", GetQPoSStart());
    }

    bool fUseSyncCheckpoints = !GetBoolArg("-nosynccheckpoints", true);

   /****************************************************************************
    * checkpoint specific code
    *
    * checkpoints are getting phased out
    * this code uses checkpoints for some spam prevention
    ***************************************************************************/
    if (fUseSyncCheckpoints)
    {
        CBlockMemIndex* pmemCheckpoint = Checkpoints::GetLastSyncCheckpoint();

        if(pmemCheckpoint && fDebug)
        {
            const CBlockMemIndex* pmemIndex = GetLastBlockIndex(pmemCheckpoint,
                                                                true);
            if(pmemIndex)
            {
                printf("ProcessBlock(): Last POS Block Height: %d \n",
                       GetMemIndexHeight("ProcessBlock", pmemIndex, &txdb));
            }
            else
            {
                printf("ProcessBlock(): Previous POS block not found.\n");
            }
        }

        if (pmemCheckpoint && (pblock->hashPrevBlock != hashBestChain) &&
            !Checkpoints::WantedByPendingSyncCheckpoint(hash))
        {
            CDiskBlockIndex diskCheckpoint;
            ReadDiskBlockIndex("ProcessBlock",
                               pmemCheckpoint,
                               diskCheckpoint,
                               &txdb);
            // Extra checks to prevent "fill up memory by spamming with bogus
            // blocks"
            int64_t deltaTime = pblock->GetBlockTime() - diskCheckpoint.nTime;
            CBigNum bnNewBlock;
            bnNewBlock.SetCompact(pblock->nBits);
            CBigNum bnRequired;
            const CBlockMemIndex* pmemLastIndex = GetLastBlockIndex(
                pmemCheckpoint,
                true);
            CDiskBlockIndex diskIndexLast;
            ReadDiskBlockIndex("ProcessBlock", pmemLastIndex, diskIndexLast, &txdb);
            int nNextHeight = diskIndexLast.nHeight + 1;
            unsigned int nLastBits = diskIndexLast.nBits;

            if (pblock->IsProofOfStake())
            {
                bnRequired.SetCompact(
                    ComputeMinStake(nLastBits, deltaTime, pblock->nTime));
                if ((GetFork(nNextHeight) < XST_FORK002) &&
                    (bnNewBlock > bnProofOfStakeLimit))
                {
                    // adjust target for big hashes
                    bnNewBlock = bnNewBlock >> 2;
                }
            }
            else if (pblock->IsProofOfWork())
            {
                bnRequired.SetCompact(ComputeMinWork(nLastBits, deltaTime));
            }

            if (bnNewBlock > bnRequired)
            {
                if (pfrom)
                {
                    pfrom->Misbehaving(100);
                }
                fProcessOK = false;
                return error("ProcessBlock() : block with too little %s",
                             pblock->IsProofOfStake() ? "proof-of-stake" :
                                                        "proof-of-work");
            }
        }

        // ppcoin: ask for pending sync-checkpoint if any
        if (!IsInitialBlockDownload())
        {
            Checkpoints::AskForPendingSyncCheckpoint(pfrom);
        }
    }
   /**************************************************************************
    * end of checkpoint specific code
    **************************************************************************/

    if (mapBlockIndex.count(pblock->hashPrevBlock))
    {
        if (pfrom && IsInitialBlockDownload())
        {
            // Node has redeemed itself, remove an orphan from its count
            pfrom->nOrphans = max((-2 * chainParams.GETBLOCKS_LIMIT),
                                  (pfrom->nOrphans - 1));
        }
    }
    else
    {
        /**********************************************************************
         * It's an ORPHAN
         **********************************************************************/
        // An orphan this far below the best block can only belong to a fork
        // that CheckForkTooLong() refuses. Asking for its parents would fetch
        // that whole fork backwards, one block at a time.
        // Blocks from before qPoS don't hold their height, but it is below
        // the start of qPoS.
        int nHeightOrphan = pblock->IsQuantumProofOfStake() ?
                                pblock->nHeight :
                                min(nBestHeight, GetQPoSStart());
        if (nHeightOrphan < (nBestHeight - chainParams.MAX_FORK_LENGTH))
        {
            printf("ProcessBlock(): ignoring orphan %d%s, too far below best "
                   "%d\n  %s\n",
                   nHeightOrphan,
                   pblock->IsQuantumProofOfStake() ? "" : " or lower",
                   nBestHeight,
                   hash.ToString().c_str());
            return true;
        }
        // We don't already have its previous block,
        //    shunt it off to holding area until we get it
        printf("ProcessBlock: ORPHAN BLOCK, %s\n    prev=%s\n",
               hash.ToString().c_str(),
               pblock->hashPrevBlock.ToString().c_str());
        CBlock* pblock2 = new CBlock(*pblock);
        // ppcoin: check proof-of-stake
        if (pblock2->IsProofOfStake())
        {
            // Limited duplicity on stake: prevents block flood attack
            // Duplicate stake allowed only when there is orphan child block
            if (setStakeSeenOrphan.count(pblock2->GetProofOfStake()) &&
                !mapOrphanBlocksByPrev.count(hash) &&
                !(fUseSyncCheckpoints &&
                  Checkpoints::WantedByPendingSyncCheckpoint(hash)))
            {
                delete pblock2;
                fProcessOK = false;
                return error(
                    "ProcessBlock() : duplicate proof-of-stake (%s, %d) for "
                    "orphan block %s",
                    pblock->GetProofOfStake().first.ToString().c_str(),
                    pblock->GetProofOfStake().second,
                    hash.ToString().c_str());
            }
            else
            {
                setStakeSeenOrphan.insert(pblock2->GetProofOfStake());
            }
        }
        // Make room first, so that the new block isn't the one evicted.
        unsigned int nEvicted = LimitOrphanBlocks(
            chainParams.MAX_ORPHAN_BLOCKS - 1,
            chainParams.MAX_ORPHAN_BLOCKS_SIZE - chainParams.MAX_BLOCK_SIZE);
        if (nEvicted > 0)
        {
            printf("mapOrphanBlocks overflow, removed %u blocks\n", nEvicted);
        }
        AddOrphanBlock(hash, pblock2);

        // Ask this guy to fill in what we're missing
        if (pfrom)
        {
            pfrom->PushGetBlocks(pmemIndexBest, GetOrphanRoot(pblock2));
            // ppcoin: getblocks may not obtain the ancestor block rejected
            // earlier by duplicate-stake check so we ask for it again directly
            if (IsInitialBlockDownload())
            {
                pfrom->nOrphans += 1;
            }
            else
            {
                pfrom->nOrphans = 0;
                pfrom->AskFor(CInv(MSG_BLOCK, WantedByOrphan(pblock2)));
            }
        }
        return true;
    }

   /**************************************************************************
    * Not an ORPHAN
    **************************************************************************/
    CBlockMemIndex *pmemIndexDeepestRewind = NULL;
    // The pregistryTemp hash will be the genesis hash for blocks preceeding
    //    the start of Junaeth (a.k.a qPoS). In this case, there is no reason
    //    to attempt to rewind the registry to the previous block.
    if ((pregistryTemp->GetBlockHash() == pblock->hashPrevBlock) ||
        (pregistryTemp->GetBlockHash() == (fTestNet ?
                          chainParams.hashGenesisBlockTestNet :
                          chainParams.hashGenesisBlockMainNet)))
    {
        if (fDebugQPoS)
        {
            printf("ProcessBlock(): no need to rewind registry to %s\n",
                   pblock->hashPrevBlock.ToString().c_str());
        }
    }
    else
    {
        printf(("ProcessBlock(): non-sequential block, "
                "rewinding registry to accept:\n  %s\n"),
               hash.ToString().c_str());
        printf("  temp: %s\n  prev: %s\n",
               pregistryTemp->GetBlockHash().ToString().c_str(),
               pblock->hashPrevBlock.ToString().c_str());
        pmemIndexDeepestRewind = mapBlockIndex[pblock->hashPrevBlock];
        CBlockMemIndex *pmemIndexFork;
        CBlockMemIndex *pmemIndexCurrent;
        pregistryTemp->SetNull();
        if (!RewindRegistry(txdb,
                            pregistryTemp.get(),
                            pmemIndexDeepestRewind,
                            pmemIndexDeepestRewind,
                            QPRegistry::NO_SNAPS,
                            pmemIndexFork,
                            pmemIndexCurrent))
        {
            fProcessOK = false;
            return error("ProcessBlock() : Could not rewind registry to prev of %s",
                         hash.ToString().c_str());
        }
    }

    // Store to disk
    // CheckBlock() was complete only if the registry was at the parent.
    const bool fFullyChecked = !fJustCheck &&
                               (pmemIndexDeepestRewind == NULL) &&
                               (pblock->hashPrevBlock == hashBestChain);
    if (!pblock->AcceptBlock(pregistryTemp.get(),
                             fIsMine,
                             fIsBootstrap,
                             fFullyChecked))
    {
        AskForBlockCopy(pfrom);
        fProcessOK = false;
        return error("ProcessBlock() : AcceptBlock FAILED %s", hash.ToString().c_str());
    }

    // Recursively process any orphan blocks that depended on this one
    vector<uint256> vWorkQueue;
    vWorkQueue.push_back(hash);
    for (unsigned int i = 0; i < vWorkQueue.size(); i++)
    {
        uint256 hashPrev = vWorkQueue[i];
        vector<uint256> vOrphans;
        for (multimap<uint256, CBlock*>::iterator mi =
                 mapOrphanBlocksByPrev.lower_bound(hashPrev);
             mi != mapOrphanBlocksByPrev.upper_bound(hashPrev);
             ++mi)
        {
            vOrphans.push_back(mi->second->GetHash());
        }
        BOOST_FOREACH(const uint256& hashOrphan, vOrphans)
        {
            bool fAccepted = AcceptOrphanBlock(txdb,
                                               mapOrphanBlocks[hashOrphan],
                                               pregistryTemp.get(),
                                               pmemIndexDeepestRewind,
                                               fIsMine,
                                               fIsBootstrap);
            printf("ProcessBlock(): accept orphan %s %s\n",
                   hashOrphan.ToString().c_str(),
                   fAccepted ? "success" : "fail");
            if (fAccepted)
            {
                vWorkQueue.push_back(hashOrphan);
            }
            EraseOrphanBlock(hashOrphan);
        }
    }

    AskForBlockCopy(pfrom);

    // Update the main registry if the temp registry is on the best block.
    // It isn't if the last orphan accepted above ended up beside the best
    //    chain. The best block may still have changed before that, and then
    //    the main registry must be replayed to it.
    const bool fTempIsBest = (hashBestChain == pregistryTemp->GetBlockHash());
    const bool fMainIsBehind = (GetFork(nBestHeight) >= XST_FORKPURCHASE) &&
                               (hashBestChain != pregistryMain->GetBlockHash());
    if (!fTempIsBest && fMainIsBehind && (pmemIndexDeepestRewind == NULL))
    {
        pmemIndexDeepestRewind = pmemIndexBest;
    }
    if (fTempIsBest || fMainIsBehind)
    {
        if (pmemIndexDeepestRewind)
        {
            // We need to replay registry from deepest rewind to best
            //    to ensure snapshots are consistent with main chain,
            //    because no snapshots were created from the temp registries.
            // Because rewinding is limited elswhere to MAX_FORK_LENGTH (5760),
            //    this should not write too many snapshots, which are written
            //    every BLOCKS_PER_SNAPSHOT (240) blocks even in cases of
            //    long forks (5760/240 = 24 max snapshots).

            // store a copy of the main registry in case this fails
            bool fExitReplay = !pregistryMain->IsInReplayMode();
            pregistryTemp->Copy(pregistryMain);
            pregistryMain->SetNull();
            CBlockMemIndex* pmemIndexForkUnused;
            CBlockMemIndex* pmemIndexCurrent;
            if (!RewindRegistry(txdb,
                                pregistryMain,
                                pmemIndexDeepestRewind,
                                pmemIndexBest,
                                QPRegistry::ALL_SNAPS,
                                pmemIndexForkUnused,
                                pmemIndexCurrent))
            {
                // restore the main registry
                pregistryMain->Copy(pregistryTemp.get());
                if (fExitReplay)
                {
                    pregistryMain->ExitReplayMode();
                }
                return error(
                    "ProcessBlock() : Couldn't rewind main registry:\n"
                    "  rewind to %d\n    %s\n  replay to %d\n    %s\n",
                    GetMemIndexHeight("ProcessBlock",
                                      pmemIndexDeepestRewind,
                                      &txdb),
                    pmemIndexDeepestRewind->GetBlockHash().ToString().c_str(),
                    nBestHeight,
                    hashBestChain.ToString().c_str());
            }
            // SetNull() put the main registry into replay mode: restore
            //    the replay state it had before the rewind, as the other
            //    registry copies do, or block production stops until
            //    CheckSynced() happens to land in a current slot window.
            if (fExitReplay)
            {
                pregistryMain->ExitReplayMode();
            }
            pregistryMain->CheckSynced();
        }
        else
        {
            // Update main registry with pregistryTemp
            // No need to replay registry for snapshots
            bool fExitReplay = !pregistryMain->IsInReplayMode();
            pregistryMain->Copy(pregistryTemp.get());
            if (fExitReplay)
            {
                pregistryMain->ExitReplayMode();
            }
            pregistryMain->CheckSynced();
        }
    }

    // Clear mempool of purchases that have aged so much that
    // the price is too low.
    int nPurchasesRemoved = mempool.removeInvalidPurchases();
    if (fDebugQPoS && nPurchasesRemoved)
    {
        printf("ProcessBlock(): removed %d purchases\n", nPurchasesRemoved);
    }

    // Clear mempool of claims that are no longer allowed.
    int nClaimsRemoved = mempool.removeInvalidClaims();
    if (fDebugQPoS && nClaimsRemoved)
    {
        printf("ProcessBlock(): removed %d claims\n", nClaimsRemoved);
    }

    // Clear mempool of feeless transactions that reference blocks
    // too deep in the chain.
    int nFeelessRemoved = mempool.removeOldFeeless();
    if (fDebugFeeless && nFeelessRemoved)
    {
        printf("ProcessBlock(): removed %d feeless transactions\n",
               nFeelessRemoved);
    }

    printf("ProcessBlock: ACCEPTED %s\n", hash.ToString().c_str());

    // ppcoin: if responsible for sync-checkpoint send it
    if (pfrom && !CSyncCheckpoint::strMasterPrivKey.empty())
    {
        Checkpoints::SendSyncCheckpoint(Checkpoints::AutoSelectSyncCheckpoint());
    }

    return true;
}

// ppcoin: sign block
bool CBlock::SignBlock(const CKeyStore& keystore,
                       const QPRegistry *pregistry)
{
    vector<valtype> vSolutions;
    txnouttype whichType;

    if (IsQuantumProofOfStake())
    {
        if (pregistry == NULL)
        {
            return error("SignBlock(): pregistry is NULL");
        }
        CPubKey pubkey;
        if (!pregistry->GetDelegateKey(nStakerID, pubkey))
        {
            return false;
        }
        CKey key;
        if (!keystore.GetKey(pubkey.GetID(), key))
        {
            return false;
        }
        if (key.GetPubKey() != pubkey)
        {
            return false;
        }
        return key.Sign(GetHash(), vchBlockSig);
    }
    else if (IsProofOfStake())
    {
        const CTxOut& txout = vtx[1].vout[1];

        if (!Solver(txout.scriptPubKey, whichType, vSolutions))
            return false;

        if (whichType == TX_PUBKEY)
        {
            // Sign
            valtype& vchPubKey = vSolutions[0];
            CKey key;

            if (!keystore.GetKey(Hash160(vchPubKey), key))
                return false;
            if (key.GetPubKey() != vchPubKey)
                return false;

            return key.Sign(GetHash(), vchBlockSig);
        }
    }
#ifdef WITH_MINER
    else  /* PoW */
    {
        for(unsigned int i = 0; i < vtx[0].vout.size(); i++)
        {
            const CTxOut& txout = vtx[0].vout[i];

            if (!Solver(txout.scriptPubKey, whichType, vSolutions))
                continue;

            if (whichType == TX_PUBKEY)
            {
                // Sign
                valtype& vchPubKey = vSolutions[0];
                CKey key;

                if (!keystore.GetKey(Hash160(vchPubKey), key))
                    continue;
                if (key.GetPubKey() != vchPubKey)
                    continue;
                if(!key.Sign(GetHash(), vchBlockSig))
                    continue;

                return true;
            }
        }
    }
#endif  /* WITH_MINER */

    printf("Sign failed\n");
    return false;
}

// ppcoin: check block signature
bool CBlock::CheckBlockSignature(const QPRegistry *pregistry) const
{
    if (GetHash() == (fTestNet ? chainParams.hashGenesisBlockTestNet :
                                 hashGenesisBlock))
        return vchBlockSig.empty();

    vector<valtype> vSolutions;
    txnouttype whichType;

    if(IsQuantumProofOfStake())
    {
        CPubKey vchPubKey;
        if (!pregistry->GetDelegateKey(nStakerID, vchPubKey))
        {
            return false;
        }
        CKey key;
        if (!key.SetPubKey(vchPubKey))
        {
            return false;
        }
        if (vchBlockSig.empty())
        {
            return false;
        }
        if (fDebugQPoS)
        {
            vector<unsigned char> vchHex = vchPubKey.Raw();
            printf("CheckBlockSignature(): key=%s\n   hash=%s\n",
                   HexStr(vchHex.begin(), vchHex.end()).c_str(),
                   GetHash().ToString().c_str());
        }
        return key.Verify(GetHash(), vchBlockSig);
    }
    else if(IsProofOfStake())
    {
        const CTxOut& txout = vtx[1].vout[1];

        if (!Solver(txout.scriptPubKey, whichType, vSolutions))
        {
            return false;
        }
        if (whichType == TX_PUBKEY)
        {
            valtype& vchPubKey = vSolutions[0];
            CKey key;
            if (!key.SetPubKey(vchPubKey))
                return false;
            if (vchBlockSig.empty())
                return false;
            return key.Verify(GetHash(), vchBlockSig);
        }
    }
    else  /* PoW */
    {
        for(unsigned int i = 0; i < vtx[0].vout.size(); i++)
        {
            const CTxOut& txout = vtx[0].vout[i];

            if (!Solver(txout.scriptPubKey, whichType, vSolutions))
            {
                return false;
            }

            if (whichType == TX_PUBKEY)
            {
                // Verify
                valtype& vchPubKey = vSolutions[0];
                CKey key;
                if (!key.SetPubKey(vchPubKey))
                    continue;
                if (vchBlockSig.empty())
                    continue;
                if(!key.Verify(GetHash(), vchBlockSig))
                    continue;

                return true;
            }
        }
    }
    return false;
}


bool CheckDiskSpace(uint64_t nAdditionalBytes)
{
    uint64_t nFreeBytesAvailable = boost::filesystem::space(GetDataDir()).available;

    // Check for nMinDiskSpace bytes (currently 50MB)
    if (nFreeBytesAvailable < (chainParams.nMinDiskSpace + nAdditionalBytes))
    {
        fShutdown = true;
        string strMessage = _("Warning: Disk space is low!");
        strMiscWarning = strMessage;
        printf("*** %s\n", strMessage.c_str());
        uiInterface.ThreadSafeMessageBox(strMessage,
                                         "Stealth",
                                         (CClientUIInterface::OK |
                                          CClientUIInterface::ICON_EXCLAMATION |
                                          CClientUIInterface::MODAL));
        StartShutdown();
        return false;
    }
    return true;
}


static boost::filesystem::path BlockFilePath(unsigned int nFile)
{
    string strBlockFn = strprintf("blk%04u.dat", nFile);
    return GetDataDir() / strBlockFn;
}


FILE* OpenBlockFile(unsigned int nFile, long int nBlockPos, const char* pszMode)
{
    if ((nFile < 1) || (nFile == (unsigned int) -1))
        return NULL;
    FILE* file = fopen(BlockFilePath(nFile).string().c_str(), pszMode);
    if (!file)
        return NULL;
    if (nBlockPos != 0 && !strchr(pszMode, 'a') && !strchr(pszMode, 'w'))
    {
        if (fseek(file, nBlockPos, SEEK_SET) != 0)
        {
            fclose(file);
            return NULL;
        }
    }
    return file;
}


static unsigned int nCurrentBlockFile = 1;

FILE* AppendBlockFile(unsigned int& nFileRet)
{
    nFileRet = 0;
    LOOP
    {
        FILE* file = OpenBlockFile(nCurrentBlockFile, 0, "ab");
        if (!file)
            return NULL;
        if (fseek(file, 0, SEEK_END) != 0)
            return NULL;
        // FAT32 file size max 4GB, fseek and ftell max 2GB, so we must stay under 2GB
        if (ftell(file) < (long)(0x7F000000 - MAX_SIZE))
        {
            nFileRet = nCurrentBlockFile;
            return file;
        }
        fclose(file);
        nCurrentBlockFile++;
    }
}

bool LoadBlockIndex(bool fAllowNew)
{
    // these are initialized for mainnet when setting global state above
    if (fTestNet)
    {
        pchMessageStart[0] = chainParams.pchMessageStartTestNet[0];
        pchMessageStart[1] = chainParams.pchMessageStartTestNet[1];
        pchMessageStart[2] = chainParams.pchMessageStartTestNet[2];
        pchMessageStart[3] = chainParams.pchMessageStartTestNet[3];

        bnProofOfStakeLimit = chainParams.bnProofOfStakeLimitTestNet;
        bnProofOfWorkLimit = chainParams.bnProofOfWorkLimitTestNet;
        nStakeMinAge = chainParams.nStakeMinAgeTestNet;
        nStakeMaxAge = chainParams.nStakeMaxAgeTestNet;
        nModifierInterval = chainParams.MODIFIER_INTERVAL_TESTNET;
        nModifierIntervalRatio = chainParams.MODIFIER_INTERVAL_RATIO_TESTNET;
        nCoinbaseMaturity = chainParams.nCoinbaseMaturityTestNet;
        nStakeTargetSpacing = chainParams.nTargetSpacingTestNet;
    }

    //
    // Load block index
    //
    CTxDB txdb("cr+");
    if (!txdb.LoadBlockIndex())
        return false;
    //txdb.Close();

    //
    // Init with genesis block
    //
    if (mapBlockIndex.empty())
    {
        if (!fAllowNew)
            return false;

        // Genesis block
        const char* pszTimestamp = chainParams.strTimestamp.c_str();
        CTransaction txNew;
        txNew.SetTxTime(chainParams.nChainStartTime);
        txNew.vin.resize(1);
        txNew.vout.resize(1);
        txNew.vin[0].scriptSig = CScript() << chainParams.nIgma << chainParams.bnIgma <<
                                 vector<unsigned char>((const unsigned char*)pszTimestamp,
                                 (const unsigned char*)pszTimestamp + strlen(pszTimestamp));
        txNew.vout[0].SetEmpty();

        CBlock block;
        block.vtx.push_back(txNew);
        block.hashPrevBlock = 0;
        block.hashMerkleRoot = block.BuildMerkleTree();
        block.nVersion = 1;
        block.nTime    = chainParams.nTimeGenesisBlock;
        block.nBits    = bnProofOfWorkLimit.GetCompact();
        block.nNonce   = chainParams.nNonceGenesisBlock;

        if (false && (block.GetHash() != hashGenesisBlock))
        {
            // This will figure out a valid hash and Nonce if you're
            // creating a different genesis block:
            uint256 hashTarget = CBigNum().SetCompact(block.nBits).getuint256();
            while (block.GetHash() > hashTarget)
            {
                 ++block.nNonce;
                 if (block.nNonce == 0)
                 {
                     printf("NONCE WRAPPED, incrementing time");
                     ++block.nTime;
                 }
            }
        }

        //// debug print
        block.print();
        printf("block.GetHash() == %s\n", block.GetHash().ToString().c_str());
        printf("block.hashMerkleRoot == %s\n", block.hashMerkleRoot.ToString().c_str());
        printf("block.nTime = %u \n", block.nTime);
        printf("block.nNonce = %u \n", block.nNonce);


        assert(block.hashMerkleRoot ==
               (fTestNet ? chainParams.hashMerkleRootTestNet :
                           chainParams.hashMerkleRootMainNet));
        assert(block.GetHash() ==
               (fTestNet ? chainParams.hashGenesisBlockTestNet :
                           chainParams.hashGenesisBlockMainNet));

        // Start new block file
        unsigned int nFile;
        long int nBlockPos;
        if (!block.WriteToDisk(nFile, nBlockPos))
            return error("LoadBlockIndex() : writing genesis block to disk failed");
        if (!block.AddToBlockIndex(nFile, (unsigned int)nBlockPos, hashGenesisBlock, pregistryMain))
            return error("LoadBlockIndex() : genesis block not accepted");

        mapBlockLookup[0] = mapBlockIndex[block.GetHash()];

        // ppcoin: initialize synchronized checkpoint
        if (!Checkpoints::WriteSyncCheckpoint(fTestNet ?
                                       chainParams.hashGenesisBlockTestNet :
                                       chainParams.hashGenesisBlockMainNet))
        {
            return error("LoadBlockIndex() : failed to init sync checkpoint");
        }
    }

    // ppcoin: if checkpoint master key changed must reset sync-checkpoint
    {
        CTxDB txdb;
        string strPubKey = "";
        if (!txdb.ReadCheckpointPubKey(strPubKey) || strPubKey != CSyncCheckpoint::strMasterPubKey)
        {
            // write checkpoint master key to db
            txdb.TxnBegin();
            if (!txdb.WriteCheckpointPubKey(CSyncCheckpoint::strMasterPubKey))
                return error("LoadBlockIndex() : failed to write new checkpoint master key to db");
            if (!txdb.TxnCommit())
                return error("LoadBlockIndex() : failed to commit new checkpoint master key to db");
            if ((!fTestNet) && !Checkpoints::ResetSyncCheckpoint())
                return error("LoadBlockIndex() : failed to reset sync-checkpoint");
        }
    }

    return true;
}

void PrintBlockTree()
{
    // pre-compute tree structure
    map<CBlockMemIndex*, vector<CBlockMemIndex*>> mapNext;
    for (CMapBlockIndex::iterator mi = mapBlockIndex.begin();
         mi != mapBlockIndex.end();
         ++mi)
    {
        CBlockMemIndex* pmemIndex = (*mi).second;
        mapNext[pmemIndex->pprev].push_back(pmemIndex);
    }

    vector<pair<int, CBlockMemIndex*>> vStack;
    vStack.push_back(make_pair(0, pmemIndexGenesisBlock));

    int nPrevCol = 0;
    while (!vStack.empty())
    {
        int nCol = vStack.back().first;
        CBlockMemIndex* pmemIndex = vStack.back().second;
        vStack.pop_back();

        // print split or gap
        if (nCol > nPrevCol)
        {
            for (int i = 0; i < nCol - 1; i++)
            {
                printf("| ");
            }
            printf("|\\\n");
        }
        else if (nCol < nPrevCol)
        {
            for (int i = 0; i < nCol; i++)
            {
                printf("| ");
            }
            printf("|\n");
        }
        nPrevCol = nCol;

        // print columns
        for (int i = 0; i < nCol; i++)
        {
            printf("| ");
        }

        // print item
        CBlock block;
        block.ReadFromDisk(pmemIndex);
        CDiskBlockIndex diskIndex;
        ReadDiskBlockIndex("PrintBlockTree", pmemIndex, diskIndex);
        printf("%d (%u,%u) %s  %08x  %s  mint %7s  tx %" PRIszu "",
               diskIndex.nHeight,
               pmemIndex->nFile,
               pmemIndex->nBlockPos,
               block.GetHash().ToString().c_str(),
               block.nBits,
               DateTimeStrFormat("%x %H:%M:%S", block.GetBlockTime()).c_str(),
               FormatMoney(diskIndex.nMint).c_str(),
               block.vtx.size());

        PrintWallets(block);

        // put the main time-chain first
        vector<CBlockMemIndex*>& vNext = mapNext[pmemIndex];
        for (unsigned int i = 0; i < vNext.size(); i++)
        {
            if (vNext[i]->pnext)
            {
                swap(vNext[0], vNext[i]);
                break;
            }
        }

        // iterate children
        for (unsigned int i = 0; i < vNext.size(); i++)
        {
            vStack.push_back(make_pair(nCol + i, vNext[i]));
        }
    }
}

bool LoadExternalBlockFile(FILE* fileIn)
{
    int64_t nStart = GetTimeMillis();

    int nLoaded = 0;
    {
        LOCK(cs_main);
        try {
            CAutoFile blkdat(fileIn, SER_DISK, CLIENT_VERSION);
            long int nPos = 0;
            while (nPos != (long int)-1 && blkdat.good() && !fRequestShutdown)
            {
                unsigned char pchData[65536];
                do
                {
                    fseek(blkdat, nPos, SEEK_SET);
                    int nRead = fread(pchData, 1, sizeof(pchData), blkdat);
                    if (nRead <= 8)
                    {
                        nPos = (long int)-1;
                        break;
                    }
                    void* nFind = memchr(pchData,
                                         pchMessageStart[0],
                                         nRead + 1 - sizeof(pchMessageStart));
                    if (nFind)
                    {
                        if (memcmp(nFind,
                                   pchMessageStart,
                                   sizeof(pchMessageStart)) == 0)
                        {
                            nPos += ((unsigned char*)nFind - pchData) +
                                    sizeof(pchMessageStart);
                            break;
                        }
                        nPos += ((unsigned char*)nFind - pchData) + 1;
                    }
                    else
                    {
                        nPos += sizeof(pchData) - sizeof(pchMessageStart) + 1;
                    }
                } while (!fRequestShutdown);
                if (nPos == (long int)-1)
                {
                    break;
                }
                fseek(blkdat, nPos, SEEK_SET);
                unsigned int nSize;
                blkdat >> nSize;
                if (nSize > 0 && nSize <= chainParams.MAX_BLOCK_SIZE)
                {
                    CBlock block;
                    blkdat >> block;
                    bool fProcessOK;
                    if (ProcessBlock(NULL, &block, fProcessOK, true))
                    {
                        nLoaded++;
                        nPos += 4 + nSize;
                    }
                    if ((nMaxHeight > 0) && (nBestHeight >= nMaxHeight))
                    {
                        break;
                    }
                }
            }
        }
        catch (exception &e) {
            printf("%s() : Deserialize or I/O error caught during load\n",
                   __PRETTY_FUNCTION__);
        }
    }
    printf("Loaded %i blocks from external file in %" PRId64 "ms\n",
           nLoaded,
           GetTimeMillis() - nStart);
    if (GetBoolArg("-quitonbootstrap", false))
    {
       printf("Quitting after bootstrap to block %d.\n", nBestHeight);
       exit(EXIT_SUCCESS);
    }
    return nLoaded > 0;
}




//////////////////////////////////////////////////////////////////////////////
//
// CAlert
//

extern map<uint256, CAlert> mapAlerts;
extern CCriticalSection cs_mapAlerts;

string GetWarnings(string strFor)
{
    int nPriority = 0;
    string strStatusBar;
    string strRPC;

    if (GetBoolArg("-testsafemode"))
        strRPC = "test";

    // Misc warnings like out of disk space and clock is wrong
    if (strMiscWarning != "")
    {
        nPriority = 1000;
        strStatusBar = strMiscWarning;
    }

    // ppcoin: if detected invalid checkpoint enter safe mode
    if (Checkpoints::hashInvalidCheckpoint != 0)
    {
        nPriority = 3000;
        strStatusBar = strRPC = "WARNING: Invalid checkpoint found! Displayed transactions may not be correct! You may need to upgrade, or notify developers.";
    }

    // Alerts
    {
        LOCK(cs_mapAlerts);
        BOOST_FOREACH(PAIRTYPE(const uint256, CAlert)& item, mapAlerts)
        {
            const CAlert& alert = item.second;
            if (alert.AppliesToMe() && (alert.nPriority > nPriority) && (alert.nID >= alert.nCancel))
            {
                nPriority = alert.nPriority;
                strStatusBar = alert.strStatusBar;
                if (nPriority > 1000)
                    strRPC = strStatusBar;  // ppcoin: safe mode for high alert
            }
        }
    }

    if (strFor == "statusbar")
        return strStatusBar;
    else if (strFor == "rpc")
        return strRPC;
    assert(!"GetWarnings() : invalid parameter");
    return "error";
}




//////////////////////////////////////////////////////////////////////////////
//
// Messages
//


bool static AlreadyHave(CTxDB& txdb, const CInv& inv)
{
    switch (inv.type)
    {
    case MSG_TX:
        {
        bool txInMap = false;
        {
           LOCK(mempool.cs);
           txInMap = (mempool.exists(inv.hash));
        }
        return txInMap ||
               mapOrphanTransactions.count(inv.hash) ||
               txdb.ContainsTx(inv.hash);
        }

    case MSG_BLOCK:
        return (mapBlockIndex.count(inv.hash) &&
                !setBlocksWanted.count(inv.hash)) ||
               IsWaitingOrphanBlock(inv.hash);
    }
    // Don't know what it is, just say we already got one
    return true;
}

bool Rollback()
{
    // rollback to 3 queues ago (3 is not arbitrary)
    uint256 hashRollback = pregistryMain->GetHashLastBlockPrev3Queue();

    printf("ROLLBACK from\n  %s to\n  %s\n",
           pindexBest->GetBlockHash().ToString().c_str(),
           hashRollback.ToString().c_str());

    CMapBlockIndex::iterator mi = mapBlockIndex.find(hashRollback);
    if (mi == mapBlockIndex.end())
    {
        return error("Rollback(): no block index to rollback to %s\n",
                     hashRollback.ToString().c_str());
    }

    CBlockMemIndex *pmemIndexRollback = mi->second;
    if (!pmemIndexRollback->IsInMainChain())
    {
        return error("Rollback(): block to rollback to not in main chain %s\n",
                     hashRollback.ToString().c_str());
    }

    // List of what to disconnect
    vector<CBlockMemIndex*> vDisconnect;
    for (CBlockMemIndex* pmemIndex = pmemIndexBest;
         pmemIndex != pmemIndexRollback;
         pmemIndex = pmemIndex->pprev)
    {
        vDisconnect.push_back(pmemIndex);
        if (pmemIndex->pprev == NULL)
        {
            break;
        }
    }

    if (vDisconnect.empty())
    {
        // this is not an error, just unusual
        printf("Rollback(): nothing to roll back to %s\n",
               hashRollback.ToString().c_str());
        return true;
    }

    printf("ROLLBACK: Disconnect %" PRIszu " blocks\n  %s\n  back to\n  %s\n",
           vDisconnect.size(),
           pindexBest->GetBlockHash().ToString().c_str(),
           hashRollback.ToString().c_str());

    CTxDB txdb;

    // Get snapshot for temp registry and replay it to pmemIndexRollback.
    // This is done before anything is changed, so that the chain and the
    // registry stay as they are if it fails.
    AUTO_PTR<QPRegistry> pregistryTemp(new QPRegistry());
    if (!pregistryTemp.get())
    {
        return error("Rollback() : creating temp registry failed");
    }

    CBlockMemIndex *pmemIndexFork = NULL;
    CBlockMemIndex *pmemIndexCurrent = NULL;
    if (!RewindRegistry(txdb,
                        pregistryTemp.get(),
                        pmemIndexRollback,
                        pmemIndexRollback,
                        QPRegistry::ALL_SNAPS,
                        pmemIndexFork,
                        pmemIndexCurrent) ||
        (pmemIndexCurrent != pmemIndexRollback))
    {
        return error("Rollback(): could not rewind registry");
    }

    if (!txdb.TxnBegin())
        return error("Rollback() : TxnBegin failed");

    // Disconnect
    list<CTransaction> vResurrect;
    BOOST_FOREACH(CBlockMemIndex* pmemIndex, vDisconnect)
    {
        CBlock block;
        if (!block.ReadFromDisk(pmemIndex))
        {
            txdb.TxnAbort();
            return error("Rollback() : ReadFromDisk for disconnect %s failed",
                         pmemIndex->GetBlockHash().ToString().c_str());
        }
        CDiskBlockIndex diskIndex;
        ReadDiskBlockIndex("Rollback", pmemIndex, diskIndex, &txdb);
        if (!block.DisconnectBlock(txdb, &diskIndex))
        {
            txdb.TxnAbort();
            return error("Rollback() : DisconnectBlock %s failed",
                         pmemIndex->GetBlockHash().ToString().c_str());
        }
        // Queue memory transactions to resurrect
        BOOST_REVERSE_FOREACH(const CTransaction& tx, block.vtx)
        {
            if (!(tx.IsCoinBase() || tx.IsCoinStake()) &&
                diskIndex.nHeight > Checkpoints::GetTotalBlocksEstimate())
            {
                vResurrect.push_front(tx);
            }
        }
    }

    if (!txdb.WriteHashBestChain(hashRollback))
    {
        txdb.TxnAbort();
        return error("Rollback() : WriteHashBestChain failed");
    }
    // Make sure it's successfully written to disk before changing memory
    // structure
    if (!txdb.TxnCommit())
    {
        return error("Rollback() : TxnCommit failed");
    }

    // Disconnect
    BOOST_FOREACH (CBlockMemIndex* pmemIndex, vDisconnect)
    {
        if (pmemIndex->pprev)
        {
            pmemIndex->pprev->pnext = NULL;
        }
        mapBlockLookup.erase(GetMemIndexHeight("Rollback", pmemIndex, &txdb));
    }

    // Resurrect memory transactions that were in the disconnected branch
    BOOST_FOREACH (CTransaction& tx, vResurrect)
    {
        tx.AcceptToMemoryPool(txdb, false);
    }

    // copy rather than assign to retain mutexes, etc.
    bool fExitReplay = !pregistryMain->IsInReplayMode();
    pregistryMain->Copy(pregistryTemp.get());
    if (fExitReplay)
    {
        pregistryMain->ExitReplayMode();
    }

    // Update best block in wallet (so we can detect restored wallets)
    const CBlockLocator locator(pmemIndexCurrent);
    ::SetBestChain(locator);

    // New best block
    pmemIndexBest = pmemIndexCurrent;

    CDiskBlockIndex diskIndexBest;
    ReadDiskBlockIndex("Rollback", pmemIndexBest, diskIndexBest, &txdb);

    delete pindexBest;
    pindexBest = new CBlockIndex(diskIndexBest);

    hashBestChain = pindexBest->GetBlockHash();
    nBestHeight = pindexBest->nHeight;
    bnBestChainTrust = pindexBest->bnChainTrust;
    nTimeBestReceived = pindexBest->nTime;
    nTransactionsUpdated++;

    printf("Rollback(): new best=%s\n"
              "    height=%d  staker=%s  trust=%s  time=%" PRIu64 " (%s)\n",
           hashBestChain.ToString().c_str(),
           nBestHeight,
           pregistryMain->GetAliasForID(pindexBest->nStakerID).c_str(),
           bnBestChainTrust.ToString().c_str(),
           pindexBest->GetBlockTime(),
           DateTimeStrFormat("%x %H:%M:%S", pindexBest->GetBlockTime()).c_str());

    printf("ROLLBACK: done\n");

    return true;
}

// For tricky interactions between nodes that store address data
//    as 16 bytes and those that store as 64 bytes.
// It attempts to read a 64 byte address from a CDataStream.
// If it can't, a 16 byte address is read (if possible).
// In both cases, the data stream is set to the read position
//    immediately following the 16 or 64 byte address.
// The nVersion parameter is meant to come from context, such as
//    a CNode version.
// Returns 0 on fail, and the appropriate protocol version on success,
//    setting the address to this protocol in the process.
int ReadAddrOfUnknownSize(CDataStream& stream,
                          CAddress& addrRet,
                          const int nSerVersion)
{
    int nStreamVersion = stream.nVersion;

    if (fDebugNet)
    {
        printf("starting stream.nVersion = %d\n", stream.nVersion);
    }

    stream.nVersion = CADDR_IP16_VERSION;
    unsigned int nIP16Size = stream.GetSerializeSize(addrRet);

    if (fDebugNet)
    {
        printf("nIP16Size = %u\n", nIP16Size);
    }

    if (stream.size() < nIP16Size)
    {
        // fail if stream isn't big enough for an IP16 address
        stream.nVersion = nStreamVersion;
        return 0;
    }

    if (fDebugNet)
    {
        printf("min(CADDR_IP16_VERS, nSerVersion) = min(%d, %d)\n",
               CADDR_IP16_VERSION,
               nSerVersion);
    }

    int nResult = min(CADDR_IP16_VERSION, nSerVersion);

    if (fDebugNet)
    {
        printf("CADDR_IP64_VERSION = %d\n", CADDR_IP64_VERSION);
    }

    stream.nVersion = CADDR_IP64_VERSION;
    unsigned int nIP64Size = stream.GetSerializeSize(addrRet);

    if (fDebugNet)
    {
        printf("nIP64Size = %u\n", nIP64Size);
    }

    // check version to avoid pointless deserialization
    if ((nSerVersion >= CADDR_IP64_VERSION) && (stream.size() >= nIP64Size))
    {
        // if a stream is consumed, it's data is erased, so work with a copy
        CDataStream streamTemp = stream;
        if (fDebugNet)
        {
            printf("streamTemp.nVersion = %d, hex:\n%s\n",
                   streamTemp.nVersion,
                   streamTemp.hex(16, "      ").c_str());
        }
        CAddress addrTemp;
        streamTemp >> addrTemp;
        if (addrTemp.IsMarkedIP64())
        {
            nResult = max(CADDR_IP64_VERSION, nSerVersion);
            if (fDebugNet)
            {
                printf("min(CADDR_IP64_VERS, nSerVersion) = min(%d, %d)\n",
                       CADDR_IP64_VERSION,
                       nSerVersion);
                printf("    IP64 addrTemp = %s\n%s\n",
                       addrTemp.ToString().c_str(),
                       addrTemp.GetHex(16, "       ").c_str());
            }
        }
        else if (fDebugNet)
        {
            printf("addrTemp is not marked IP64!\n");
            printf("    unmarked addrTemp = %s\n%s\n",
                   addrTemp.ToString().c_str(),
                   addrTemp.GetHex(16, "       ").c_str());
        }
    }
    stream.nVersion = nResult;
    stream >> addrRet;
    stream.nVersion = nStreamVersion;
    return nResult;
}


// Messages:
//   version
//   verack
//   addr
//   inv
//   getdata
//   getblocks
//   checkpoint
//   getheaders
//   tx
//   block
//   getaddr
//   mempool
//   checkorder
//   reply
//   ping
//   alert
bool static ProcessMessage(CNode* pfrom, string strCommand, CDataStream& vRecv)
{
    static int64_t nTimeLastPushGetBlocks = GetTime();

    if (fDebug) {
         printf("ProcessMessage(): pfrom-addr %s\n",
                pfrom->addrName.c_str());
    }
    static map<CService, CPubKey> mapReuseKey;
    RandAddSeedPerfmon();
    if (fDebugNet)
    {
        printf("received: %s (%" PRIszu " bytes)\n",
               strCommand.c_str(),
               vRecv.size());
        if ((strCommand != "block") &&
            (strCommand != "getblocks") &&
            (strCommand != "inv"))
        {
            string strHex = HexStr(vRecv.begin(), vRecv.end(), true);
            printf("%s\n", ChunkHex(strHex, 16, "    ").c_str());
        }
    }
    if (mapArgs.count("-dropmessagestest") &&
        GetRand(atoi(mapArgs["-dropmessagestest"])) == 0)
    {
        printf("dropmessagestest DROPPING RECV MESSAGE\n");
        return true;
    }

    // The following code has the unintended side-effect of adding
    // seed nodes twice. I'm leaving these comments to remind me
    // to deal with seed nodes' being discovered twice.
    //    static const char*(*strOnionSeed)[1] = fTestNet ? strTestNetOnionSeed
    //                                                    : strMainNetOnionSeed;

    // seed nodes have license to send version as much as they want
    // bool isOnionSeed;
    // isOnionSeed = false;

    // for (unsigned int seed_idx = 0; strOnionSeed[seed_idx][0] != NULL;
    //      seed_idx++)
    // {
    //     if (pfrom->addr.ToString().c_str() == strOnionSeed[seed_idx][0])
    //     {
    //         isOnionSeed = true;
    //         break;
    //     }
    // }

    // if ((strCommand == "version") && (isOnionSeed == false))
    if (strCommand == "version")
    {
        // Each connection can only send one version message
        if (pfrom->nVersion != 0)
        {
            if (fDebugNet)
            {
               printf("Partner %s already has version: %d\n",
                      pfrom->addrName.c_str(),
                      pfrom->nVersion);
            }
            pfrom->Misbehaving(1);
            if (pfrom->GetMisbehavior() > 1)
            {
                return false;
            }
        }

        int64_t nTime;

        CAddress addrMe;
        CAddress addrFrom;

        uint64_t nNonce = 1;
        uint64_t verification_token = 0;

        vRecv >> pfrom->nVersion >> pfrom->nServices >> nTime;
        int nProtocol = vRecv.nVersion;

        if (fDebugNet)
        {
            printf("nProtocol = vRecv.nVersion (Partner Version) = %d\n",
                   nProtocol);
        }

        // Be ready for future versions that serialize
        //    addresses to 64 bytes exclusively.
        if (pfrom->nVersion > CADDR_IP64_VERSION)
        {
            vRecv >> addrMe;
        }
        else
        {
            nProtocol = ReadAddrOfUnknownSize(vRecv,
                                              addrMe,
                                              pfrom->nVersion);
            if (nProtocol == 0)
            {
                printf("partner %s sent malformed version message\n",
                       pfrom->addrName.c_str());
                pfrom->Misbehaving(25);
                return false;
            }
            if (fDebugNet)
            {
               printf("   Me: %s\n%s\n",
                      addrMe.ToString().c_str(),
                      addrMe.GetHex(16, "       ").c_str());
            }
        }

        if (pfrom->nVersion < GetMinPeerProtoVersion(nBestHeight))
        {
            // disconnect from peers older than this proto version
            printf("partner %s using obsolete version %i; disconnecting\n",
                   pfrom->addrName.c_str(), pfrom->nVersion);
            pfrom->fDisconnect = true;
            return false;
        }

        if (!vRecv.empty())
        {
            vRecv.nVersion = nProtocol;
            vRecv >> addrFrom;
            vRecv.nVersion = pfrom->nVersion;
            if (fDebugNet)
            {
                printf("   From: %s\n%s\n",
                       addrFrom.ToString().c_str(),
                       addrFrom.GetHex(16, "       ").c_str());
            }
            vRecv >> verification_token >> nNonce;
        }
        if (!vRecv.empty())
        {
            vRecv >> pfrom->strSubVer;
            if (fDebugNet)
            {
                printf("  Sub-Version: \"%s\"\n", pfrom->strSubVer.c_str());
            }

            pfrom->cleanSubVer = SanitizeString(pfrom->strSubVer);
        }
        if (!vRecv.empty())
        {
            vRecv >> pfrom->nStartingHeight;
            if (fDebugNet)
            {
                printf("  Starting Height: %d\n", pfrom->nStartingHeight);
            }
        }

        if (pfrom->fInbound && addrMe.IsRoutable())
        {
            pfrom->addrLocal = addrMe;
            SeenLocal(addrMe);
        }

        // Disconnect if we connected to ourself
        if (nNonce == nLocalHostNonce && nNonce > 1)
        {
            printf("connected to self at %s, disconnecting\n",
                   pfrom->addrName.c_str());
            pfrom->fDisconnect = true;
            return true;
        }

        // ppcoin: record my external IP reported by peer
        if (addrFrom.IsRoutable() && addrMe.IsRoutable())
        {
            addrSeenByPeer = addrMe;
        }

        // Be shy and don't send version until we hear
        if (fDebugNet)
        {
            printf("ProcessMessage(): %s\n", pfrom->addrName.c_str());
        }

        pfrom->vSend.SetVersion(min(pfrom->nVersion, PROTOCOL_VERSION));
        pfrom->PushVersion();

        pfrom->fClient = !(pfrom->nServices & NODE_NETWORK);

        AddTimeData(pfrom->addr, nTime);

        // Change version
        pfrom->PushMessage("verack");

        if (!pfrom->fInbound)
        {
            // Advertise our address
            if (!IsInitialBlockDownload())
            {
                CAddress addr = GetLocalAddress(&pfrom->addr);
                if (addr.IsRoutable())
                {
                    pfrom->PushAddress(addr);
                }
            }

            // Get recent addresses
            if (pfrom->fOneShot ||
                (pfrom->nVersion >= CADDR_TIME_VERSION) ||
                (addrman.size() < 1000))
            {
                pfrom->PushMessage("getaddr");
                pfrom->fGetAddr = true;
            }
            addrman.Good(pfrom->addr);
        }
        else
        {
            addrFrom.SetPort(GetDefaultPort());
            // a second version message can claim another address
            pfrom->fVerified = false;
            pfrom->addr = addrFrom;
            if (CNode::IsBanned(addrFrom))
            {
                printf("connection from %s dropped (banned)\n",
                       addrFrom.ToString().c_str());
                pfrom->fDisconnect = true;
                return true;
            }
            if (addrman.CheckVerificationToken(addrFrom, verification_token))
            {
                printf("connection from %s verified\n",
                       addrFrom.ToString().c_str());
                pfrom->fVerified = true;
                addrman.Good(pfrom->addr);
            }
            else
            {
                printf("couldn't verify %s\n", addrFrom.ToString().c_str());
                addrman.SetReconnectToken(addrFrom, verification_token);
            }
        }

        // Ask the first connected node for block updates
        static int nAskedForBlocks = 0;
        if (!pfrom->fClient && !pfrom->fOneShot &&
            (pfrom->nStartingHeight > (nBestHeight - 720)) &&
            (pfrom->nVersion < NOBLKS_VERSION_START ||
             pfrom->nVersion >= NOBLKS_VERSION_END) &&
             (nAskedForBlocks < 1 || vNodes.size() <= 1))
        {
            nAskedForBlocks++;
            pfrom->PushGetBlocks(pmemIndexBest, uint256(0));
            nTimeLastPushGetBlocks = GetTime();
        }

        // Relay alerts
        {
            LOCK(cs_mapAlerts);
            BOOST_FOREACH (PAIRTYPE(const uint256, CAlert) & item, mapAlerts)
            {
                item.second.RelayTo(pfrom);
            }
        }

        // ppcoin: relay sync-checkpoint
        {
            LOCK(Checkpoints::cs_hashSyncCheckpoint);
            if (!Checkpoints::checkpointMessage.IsNull())
            {
                Checkpoints::checkpointMessage.RelayTo(pfrom);
            }
        }

        pfrom->fSuccessfullyConnected = true;

        printf(("receive version message: %s: version %d, blocks=%d, us=%s, "
                "them=%s, peer=%s, verification=%" PRId64 "\n"),
               pfrom->cleanSubVer.c_str(),
               pfrom->nVersion,
               pfrom->nStartingHeight,
               addrMe.ToString().c_str(),
               addrFrom.ToString().c_str(),
               pfrom->addrName.c_str(),
               verification_token);

        cPeerBlockCounts.input(pfrom->nStartingHeight);

        // ppcoin: ask for pending sync-checkpoint if any
        if (!IsInitialBlockDownload())
        {
            Checkpoints::AskForPendingSyncCheckpoint(pfrom);
        }
    }

    else if (strCommand == "verack")
    {
        pfrom->vRecv.SetVersion(min(pfrom->nVersion, PROTOCOL_VERSION));
    }

    else if (pfrom->nVersion == 0)
    {
        // Must have a version message before anything else
        if (fDebugNet)
        {
           printf("Partner %s version out of order (%s)\n",
                  pfrom->addrName.c_str(),
                  strCommand.c_str());
        }
        pfrom->Misbehaving(1);
    }

    else if (strCommand == "addr")
    {
        vector<int> vSerVersions;
        vector<CAddress> vAddr;

        // Be ready for future versions that serialize
        //    addresses to 64 bytes exclusively.
        if (pfrom->nVersion > CADDR_IP64_VERSION)
        {
            vRecv >> vAddr;
        }
        else
        {
            size_t nAddrs = ReadCompactSize(vRecv);
            CAddress addr;
            while (vRecv.size() >= vRecv.GetSerializeSize(addr))
            {
                int nSerVersion = ReadAddrOfUnknownSize(vRecv,
                                                        addr,
                                                        pfrom->nVersion);
                if (nSerVersion == 0)
                {
                    printf("partner %s sent malformed addr message\n",
                           pfrom->addrName.c_str());
                    pfrom->Misbehaving(25);
                    return false;
                }
                vSerVersions.push_back(nSerVersion);
                vAddr.push_back(addr);
            }
            if (vAddr.size() != nAddrs)
            {
                printf("TSNH: expected %zu addresses, got %zu\n",
                       vAddr.size(),
                       nAddrs);
            }
        }
        if (fDebugNet)
        {
            printf("received %zu addresses from %s (%d)\n",
                    vAddr.size(),
                    pfrom->addrName.c_str(),
                    pfrom->nVersion);
            unsigned int i = 0;
            for (const auto& addr : vAddr)
            {
                printf("    addr: %s (v%d)\n",
                       addr.ToString().c_str(),
                       vSerVersions.size() > i ? vSerVersions[i] : -1);
                i += 1;
            }
        }

        // Don't want addr from older versions unless seeding
        if (pfrom->nVersion < CADDR_TIME_VERSION && addrman.size() > 1000)
        {
            return true;
        }
        if (vAddr.size() > 1000)
        {
            pfrom->Misbehaving(20);
            return error("message addr size() = %" PRIszu "", vAddr.size());
        }

        // Store the new addresses
        vector<CAddress> vAddrOk;
        int64_t nNow = GetAdjustedTime();
        int64_t nSince = nNow - 10 * 60;
        BOOST_FOREACH (CAddress& addr, vAddr)
        {
            if (fShutdown)
            {
                return true;
            }
            if (addr.nTime <= 100000000 || addr.nTime > nNow + 10 * 60)
            {
                addr.nTime = nNow - 5 * 24 * 60 * 60;
            }
            pfrom->AddAddressKnown(addr);
            bool fReachable = IsReachable(addr);
            if (addr.nTime > nSince && !pfrom->fGetAddr &&
                vAddr.size() <= 10 && addr.IsRoutable())
            {
                // Relay to a limited number of other nodes
                {
                    LOCK(cs_vNodes);
                    // Use deterministic randomness to send to the same nodes
                    // for 24 hours at a time so the setAddrKnowns of the
                    // chosen nodes prevent repeats
                    static uint256 hashSalt;
                    if (hashSalt == 0)
                    {
                        hashSalt = GetRandHash();
                    }
                    uint64_t hashAddr = addr.GetHash();
                    uint256 hashRand = hashSalt ^ (hashAddr << 32) ^
                                       ((GetTime() + hashAddr) /
                                        (24 * 60 * 60));
                    hashRand = Hash(BEGIN(hashRand), END(hashRand));
                    multimap<uint256, CNode*> mapMix;
                    BOOST_FOREACH (CNode* pnode, vNodes)
                    {
                        if (pnode->nVersion < CADDR_TIME_VERSION)
                        {
                            continue;
                        }
                        unsigned int nPointer;
                        memcpy(&nPointer, &pnode, sizeof(nPointer));
                        uint256 hashKey = hashRand ^ nPointer;
                        hashKey = Hash(BEGIN(hashKey), END(hashKey));
                        mapMix.insert(make_pair(hashKey, pnode));
                    }
                    // limited relaying of addresses outside our network(s)
                    int nRelayNodes = fReachable ? 2 : 1;
                    for (multimap<uint256, CNode*>::iterator mi =
                             mapMix.begin();
                         mi != mapMix.end() && nRelayNodes-- > 0;
                         ++mi)
                    {
                        ((*mi).second)->PushAddress(addr);
                    }
                }
            }
            // Do not store addresses outside our network
            if (fReachable)
            {
                vAddrOk.push_back(addr);
            }
        }
        addrman.Add(vAddrOk, pfrom->addr, 2 * 60 * 60);
        if (vAddr.size() < 1000)
        {
            pfrom->fGetAddr = false;
        }
        if (pfrom->fOneShot)
        {
            pfrom->fDisconnect = true;
        }
    }

    else if (strCommand == "inv")
    {
        if (fDebugNet)
        {
            printf("ProcessMessage(): inv\n");
        }
        vector<CInv> vInv;
        vRecv >> vInv;
        if (vInv.size() > chainParams.MAX_INV_SZ)
        {
            pfrom->Misbehaving(20);
            return error("message inv size() = %" PRIszu "", vInv.size());
        }

        // find last block in inv vector
        unsigned int nLastBlock = (unsigned int)(-1);
        for (unsigned int nInv = 0; nInv < vInv.size(); nInv++)
        {
            if (vInv[vInv.size() - 1 - nInv].type == MSG_BLOCK)
            {
                nLastBlock = vInv.size() - 1 - nInv;
                break;
            }
        }
        CTxDB txdb("r");
        // last orphan block in the inv
        const CBlock* pblockOrphan = NULL;
        for (unsigned int nInv = 0; nInv < vInv.size(); nInv++)
        {
            const CInv &inv = vInv[nInv];

            if (fShutdown)
            {
                return true;
            }
            pfrom->AddInventoryKnown(inv);

            bool fAlreadyHave = AlreadyHave(txdb, inv);
            if (fDebugNet)
            {
                printf("   got inventory: %s  %s\n",
                       inv.ToString().c_str(),
                       fAlreadyHave ? "have" : "new");
            }

            if (!fAlreadyHave)
            {
                if (fDebugNet)
                {
                    printf("   not already have %s\n", inv.ToString().c_str());
                }
                pfrom->AskFor(inv);
            }
            else if (inv.type == MSG_BLOCK && mapOrphanBlocks.count(inv.hash))
            {
                if (fDebugNet)
                {
                    printf("   map orphans count %s inv.hash\n",
                                            inv.ToString().c_str());
                }

                pblockOrphan = mapOrphanBlocks[inv.hash];
            }
            else if (nInv == nLastBlock)
            {
                if (fDebugNet)
                {
                    printf("   inv is last block %s\n", inv.ToString().c_str());
                }
                // In case we are on a very long side-chain, it is possible
                // that we already have the last block in an inv bundle sent in
                // response to getblocks. Try to detect this situation and push
                // another getblocks to continue.

                pfrom->PushGetBlocks(mapBlockIndex[inv.hash], uint256(0));
                if (fDebugNet)
                {
                    printf("   force request: %s\n", inv.ToString().c_str());
                }
            }

            // Track requests for our stuff
            Inventory(inv.hash);
        }

        // One request is enough for any number of orphans, as it asks for
        // everything from the best block on. Sending one for each would let
        // a single inv trigger tens of thousands of requests.
        if (pblockOrphan)
        {
            pfrom->PushGetBlocks(pmemIndexBest, GetOrphanRoot(pblockOrphan));
        }
    }

    else if (strCommand == "getdata")
    {
        if (fDebugNet)
        {
            printf("received getdata from %s\n",
                   pfrom->addrName.c_str());
        }
        vector<CInv> vInv;
        vRecv >> vInv;
        if (vInv.size() > chainParams.MAX_INV_SZ)
        {
            pfrom->Misbehaving(20);
            return error("message getdata size() = %" PRIszu "", vInv.size());
        }

        if (fDebugNet || (vInv.size() != 1))
        {
            printf("   (%" PRIszu " invsz from %s)\n",
                   vInv.size(),
                   pfrom->addrName.c_str());
        }

        BOOST_FOREACH(const CInv& inv, vInv)
        {
            if (fShutdown)
                return true;
            if (fDebugNet)
            {
                printf("   for: %s\n", inv.ToString().c_str());
            }

            if (inv.type == MSG_BLOCK)
            {
                // Send block from disk
                CMapBlockIndex::iterator mi = mapBlockIndex.find(inv.hash);
                if (mi != mapBlockIndex.end())
                {
                    CBlock block;
                    block.ReadFromDisk((*mi).second);
                    if (fDebugNet)
                    {
                        printf("   pushing block message to %s\n     %s\n",
                               pfrom->addrName.c_str(),
                               block.GetHash().ToString().c_str());
                    }
                    pfrom->PushMessage("block", block);

                    // Trigger them to send a getblocks request for the next
                    // batch of inventory
                    if (inv.hash == pfrom->hashContinue)
                    {
                        // ppcoin: send latest proof-of-work block to allow the
                        // download node to accept as orphan (proof-of-stake
                        // block might be rejected by stake connection check)
                        vector<CInv> vInv;
                        vInv.push_back(
                            CInv(MSG_BLOCK,
                                 GetLastBlockIndex(pmemIndexBest, false)
                                     ->GetBlockHash()));
                        pfrom->PushMessage("inv", vInv);
                        pfrom->hashContinue = 0;
                    }
                }
            }
            else if (inv.IsKnownType())
            {
                // Send stream from relay memory
                bool pushed = false;
                {
                    LOCK(cs_mapRelay);
                    map<CInv, CDataStream>::iterator mi = mapRelay.find(inv);
                    if (mi != mapRelay.end())
                    {
                        if (inv.type == MSG_TX)
                        {
                            // don't act as a transaction relay if we are behind
                            if (((GetFork(nBestHeight) >= XST_FORKQPOS) &&
                                 (pregistryMain->IsInReplayMode())) ||
                                IsInitialBlockDownload())
                            {
                                 Inventory(inv.hash);
                                 continue;
                            }
                            CDataStream vRecv((*mi).second);
                            CTransaction tx;
                            vRecv >> tx;
                            // The feework may have become too deep since the
                            // tx was accepted.
                            if (!CanRelayFeework(tx))
                            {
                                Inventory(inv.hash);
                                continue;
                            }
                            // QPoS transactions are state-dependent, so must
                            // be checked against the best state of the
                            // blockchain before they are relayed.
                            if (tx.IsQPoSTx())
                            {
                                if (!mempool.exists(inv.hash))
                                {
                                    // If it doesn't get into mempool, drop it.
                                    // If it does get in, push it from the mempool.
                                    CTxDB txdb("r");
                                    if (!tx.AcceptToMemoryPool(txdb, true))
                                    {
                                        Inventory(inv.hash);
                                        continue;
                                    }
                                }
                            }
                            pfrom->PushMessage(inv.GetCommand(), (*mi).second);
                            pushed = true;
                        }
                        else
                        {
                            pfrom->PushMessage(inv.GetCommand(), (*mi).second);
                            pushed = true;
                        }
                    }
                }
                // don't act as a transaction relay if we are behind
                if ((!pushed) &&
                    (inv.type == MSG_TX) &&
                    ((GetFork(nBestHeight) < XST_FORKQPOS) ||
                     (!(pregistryMain->IsInReplayMode()))) &&
                    (!IsInitialBlockDownload()))
                {
                    LOCK(mempool.cs);
                    if (mempool.exists(inv.hash))
                    {
                        CTransaction tx = mempool.lookup(inv.hash);
                        if (!CanRelayFeework(tx))
                        {
                            Inventory(inv.hash);
                            continue;
                        }
                        // QPoS transactions are checked by
                        // seeing if they can get accepted into the mempool
                        if (tx.IsQPoSTx())
                        {
                            mempool.remove(tx);
                            CTxDB txdb("r");
                            if (!tx.AcceptToMemoryPool(txdb, true))
                            {
                                Inventory(inv.hash);
                                continue;
                            }
                        }
                        CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
                        ss.reserve(1000);
                        ss << tx;
                        pfrom->PushMessage("tx", ss);
                    }
                }
            }

            // Track requests for our stuff
            Inventory(inv.hash);
        }
    }

    else if (strCommand == "getblocks")
    {
        if (pfrom->nVersion < GetMinPeerProtoVersion(nBestHeight))
        {
            printf("partner %s using obsolete version %i; disconnecting\n",
                   pfrom->addrName.c_str(),
                   pfrom->nVersion);
            pfrom->fDisconnect = true;
            return false;
        }

        CBlockLocator locator;
        uint256 hashStop;
        vRecv >> locator >> hashStop;

        // Find the last block the caller has in the main chain
        CBlockMemIndex* pmemIndex = locator.GetBlockIndex();

        // Send the rest of the chain
        if (pmemIndex)
        {
            pmemIndex = pmemIndex->pnext;
        }
        int nLimit = chainParams.GETBLOCKS_LIMIT;

        if (fDebugNet)
        {
            printf("getblocks %s: %d to %s limit %d\n",
                   pfrom->addrName.c_str(),
                   (pmemIndex ? GetMemIndexHeight("getblocks", pmemIndex)
                              : -1),
                   hashStop.ToString().c_str(),
                   nLimit);
        }

        for (; pmemIndex; pmemIndex = pmemIndex->pnext)
        {
            CDiskBlockIndex diskIndex;
            ReadDiskBlockIndex("getblocks", pmemIndex, diskIndex);
            if (pmemIndex->GetBlockHash() == hashStop)
            {
                if (fDebugNet)
                {
                    printf("  getblocks stopping at %d\n    %s\n",
                           diskIndex.nHeight,
                           pmemIndex->GetBlockHash().ToString().c_str());
                }

                // ppcoin: tell downloading node about the latest block if it's
                // without risk of being rejected due to stake connection check
                if ((GetFork(pindexBest->nHeight) >= XST_FORKQPOS) &&
                    (hashStop != hashBestChain) &&
                    ((diskIndex.GetBlockTime() + nStakeMinAge) >
                     pindexBest->GetBlockTime()))
                {
                    if (!pfrom->PushInventory(
                            CInv(MSG_BLOCK, hashBestChain)) &&
                        fDebugNet)
                    {
                        printf("  couldn't push best chain inventory %d\n    "
                               "%s\n",
                               diskIndex.nHeight,
                               pmemIndex->GetBlockHash().ToString().c_str());
                    }
                }
                break;
            }
            if (!pfrom->PushInventory(
                    CInv(MSG_BLOCK, pmemIndex->GetBlockHash())))
            {
                // Usually the peer already has this inventory, e.g. a peer
                // stuck on a fork asking for the same blocks over and over.
                if (fDebugNet)
                {
                    printf("couldn't push inventory %d to %s: stopping\n"
                           "    %s\n",
                           diskIndex.nHeight,
                           pfrom->addrName.c_str(),
                           pmemIndex->GetBlockHash().ToString().c_str());
                }
                // When this block is requested, we'll send an inv that'll make them
                // getblocks the next batch of inventory.
                pfrom->hashContinue = pmemIndex->GetBlockHash();
                break;
            }
            if (--nLimit <= 0)
            {
                if (fDebugNet)
                {
                    printf("  getblocks stopping at limit %d %s\n",
                           diskIndex.nHeight,
                           pmemIndex->GetBlockHash().ToString().c_str());
                }

                // When this block is requested, we'll send an inv that'll make them
                // getblocks the next batch of inventory.
                pfrom->hashContinue = pmemIndex->GetBlockHash();
                break;
            }
        }
    }

    else if (strCommand == "checkpoint")
    {
        CSyncCheckpoint checkpoint;
        vRecv >> checkpoint;

        if (checkpoint.ProcessSyncCheckpoint(pfrom))
        {
            // Relay
            pfrom->hashCheckpointKnown = checkpoint.hashCheckpoint;
            LOCK(cs_vNodes);
            BOOST_FOREACH(CNode* pnode, vNodes)
                checkpoint.RelayTo(pnode);
        }
    }

    else if (strCommand == "getheaders")
    {
        CBlockLocator locator;
        uint256 hashStop;
        vRecv >> locator >> hashStop;

        CBlockMemIndex* pmemIndex = NULL;
        if (locator.IsNull())
        {
            // If locator is null, return the hashStop block
            CMapBlockIndex::iterator mi = mapBlockIndex.find(hashStop);
            if (mi == mapBlockIndex.end())
            {
                return true;
            }
            pmemIndex = (*mi).second;
        }
        else
        {
            // Find the last block the caller has in the main chain
            pmemIndex = locator.GetBlockIndex();
            if (pmemIndex)
            {
                pmemIndex = pmemIndex->pnext;
            }
        }

        vector<CBlock> vHeaders;
        int nLimit = 2000;
        printf("getheaders %d to %s\n",
               (pmemIndex ? GetMemIndexHeight("getheaders", pmemIndex) : -1),
               hashStop.ToString().c_str());
        for (; pmemIndex; pmemIndex = pmemIndex->pnext)
        {
            CDiskBlockIndex diskIndex;
            ReadDiskBlockIndex("getheaders", pmemIndex, diskIndex);
            vHeaders.push_back(diskIndex.GetBlockHeader());
            if (--nLimit <= 0 || pmemIndex->GetBlockHash() == hashStop)
            {
                break;
            }
        }
        pfrom->PushMessage("headers", vHeaders);
    }

    else if (strCommand == "tx")
    {
        vector<uint256> vWorkQueue;
        vector<uint256> vEraseQueue;
        CDataStream vMsg(vRecv);
        CTxDB txdb("r");
        CTransaction tx;
        vRecv >> tx;

        CInv inv(MSG_TX, tx.GetHash());
        pfrom->AddInventoryKnown(inv);

        bool fMissingInputs = false;

        if (tx.AcceptToMemoryPool(txdb, true, &fMissingInputs))
        {
            SyncWithWallets(tx, NULL, true);
            RelayTransaction(tx, inv.hash);
            mapAlreadyAskedFor.erase(inv);
            vWorkQueue.push_back(inv.hash);
            vEraseQueue.push_back(inv.hash);

            // Recursively process any orphan transactions that depended on
            // this one
            for (unsigned int i = 0; i < vWorkQueue.size(); i++)
            {
                uint256 hashPrev = vWorkQueue[i];
                for (map<uint256, CDataStream*>::iterator mi =
                         mapOrphanTransactionsByPrev[hashPrev].begin();
                     mi != mapOrphanTransactionsByPrev[hashPrev].end();
                     ++mi)
                {
                    const CDataStream& vMsg = *((*mi).second);
                    CTransaction tx;
                    CDataStream(vMsg) >> tx;
                    CInv inv(MSG_TX, tx.GetHash());
                    bool fMissingInputs2 = false;

                    if (tx.AcceptToMemoryPool(txdb, true, &fMissingInputs2))
                    {
                        printf("   accepted orphan tx %s\n",
                               inv.hash.ToString().c_str());
                        SyncWithWallets(tx, NULL, true);
                        RelayMessage(inv, vMsg);
                        mapAlreadyAskedFor.erase(inv);
                        vWorkQueue.push_back(inv.hash);
                        vEraseQueue.push_back(inv.hash);
                    }
                    else if (!fMissingInputs2)
                    {
                        // invalid orphan
                        vEraseQueue.push_back(inv.hash);
                        printf("   removed invalid orphan tx %s\n",
                               inv.hash.ToString().c_str());
                    }
                }
            }

            BOOST_FOREACH (uint256 hash, vEraseQueue)
            {
                EraseOrphanTx(hash);
            }
        }
        else if (fMissingInputs)
        {
            AddOrphanTx(vMsg);

            // DoS prevention: do not allow mapOrphanTransactions to grow
            // unbounded
            unsigned int nEvicted = LimitOrphanTxSize(
                chainParams.MAX_ORPHAN_TRANSACTIONS);
            if (nEvicted > 0)
            {
                printf("mapOrphan overflow, removed %u tx\n", nEvicted);
            }
        }
        else if (fInsufficientFeework && !AllowInsufficientFeework(pfrom))
        {
            tx.DoS(100, error("ProcessMessage() : "
                                 "too many txs with insufficient feework"));
        }
        if (tx.nDoS)
        {
            pfrom->Misbehaving(tx.nDoS);
        }
    }

    else if ((strCommand == "block") &&
             ((nMaxHeight <= 0) || (nBestHeight < nMaxHeight)))
    {
        CBlock block;
        vRecv >> block;

        if (fDebugNet)
        {
            printf("Received block %s from %s\n",
                               block.GetHash().ToString().c_str(),
                               pfrom->addrName.c_str());
        }

        CInv inv(MSG_BLOCK, block.GetHash());
        pfrom->AddInventoryKnown(inv);

        bool fProcessOK = false;
        bool fCheck = true;

        CBlockMemIndex* pmemIndexFork = NULL;

        if (block.hashPrevBlock == hashBestChain)
        {
            pmemIndexFork = pmemIndexBest;
            if (fDebug)
            {
                printf("Processing block fully: %s\n"
                       "   best=%s\n"
                       "   prev=%s, fork=%u (FORKQPOS=%u)\n",
                       block.GetHash().ToString().c_str(),
                       hashBestChain.ToString().c_str(),
                       block.hashPrevBlock.ToString().c_str(),
                       GetFork(block.nHeight),
                       XST_FORKQPOS);
            }

            ProcessBlock(pfrom, &block, fProcessOK);
            fCheck = false;
        }
        else if (mapBlockIndex.count(block.hashPrevBlock))
        {
            CBlockMemIndex* pmemIndexPrev = mapBlockIndex[block.hashPrevBlock];
            printf("Previous of new nonsequential block %d is known:\n"
                   "  Prev: %s\n  This: %s\n",
                   GetMemIndexHeight("block", pmemIndexPrev) + 1,
                   pmemIndexPrev->GetBlockHash().ToString().c_str(),
                   block.GetHash().ToString().c_str());
            CBlockMemIndex* pmemIndex = pmemIndexPrev;
            int nMemIndexHeight = GetMemIndexHeight("block", pmemIndex);
            while (pmemIndex && (nMemIndexHeight > pindexBest->nHeight))
            {
                if (!pmemIndexFork)
                {
                    if (pmemIndex->IsInMainChain())
                    {
                        pmemIndexFork = pmemIndex;
                    }
                }
                pmemIndex = pmemIndex->pprev;
                nMemIndexHeight -= 1;
            }
            if (pmemIndex && (pmemIndex == pmemIndexBest))
            {
                // The chain from pmemIndexBest to this block has somehow
                // avoided being properly linked, but since it builds on the
                // best chain, we assume it is best and set it as such.
                printf("Setting best chain for prev of nonsequential block:\n"
                       "  this=%s\n"
                       "  best=%s\n"
                       "  prev=%s, fork=%u (FORKQPOS=%u)\n",
                       block.GetHash().ToString().c_str(),
                       hashBestChain.ToString().c_str(),
                       block.hashPrevBlock.ToString().c_str(),
                       GetFork(block.nHeight),
                       XST_FORKQPOS);

                CTxDB txdb;
                AUTO_PTR<QPRegistry> pregistryTemp(
                    new QPRegistry(pregistryMain));
                if (!pregistryTemp.get())
                {
                    return error(
                        "ProcessMessage(): could not create temp registry\n");
                }
                pregistryTemp->CheckSynced();
                bool fReorganized;
                CBlock blockPrev;
                hashAskForCopy = 0;
                if (!blockPrev.ReadFromDisk(pmemIndexPrev))
                {
                    BlockCopyFailed(pmemIndexPrev);
                    AskForBlockCopy(pfrom);
                    return error("ProcessMessag(): ReadFromDisk failed");
                }
                if (blockPrev.SetBestChain(txdb,
                                           pmemIndexPrev,
                                           pregistryTemp.get(),
                                           fReorganized))
                {
                    printf("Chain %s reorganized.\n",
                           fReorganized ? "was" : "was not");
                    // SetBestChain() only replays the registry for a
                    // reorganization. Otherwise it is still at the previous
                    // best block, so bring it to the new one. If it stayed
                    // behind, then the next valid blocks would be refused.
                    if ((GetFork(nBestHeight) >= XST_FORKPURCHASE) &&
                        (pregistryTemp->GetBlockHash() != hashBestChain))
                    {
                        CBlockMemIndex* pmemIndexForkUnused;
                        CBlockMemIndex* pmemIndexCurrent;
                        pregistryTemp->SetNull();
                        if (!RewindRegistry(txdb,
                                            pregistryTemp.get(),
                                            pmemIndexBest,
                                            pmemIndexBest,
                                            QPRegistry::ALL_SNAPS,
                                            pmemIndexForkUnused,
                                            pmemIndexCurrent))
                        {
                            return error("ProcessMessage(): could not replay "
                                         "registry to best block");
                        }
                    }
                    bool fExitReplay = !pregistryMain->IsInReplayMode();
                    pregistryMain->Copy(pregistryTemp.get());
                    if (fExitReplay)
                    {
                        pregistryMain->ExitReplayMode();
                    }
                    ProcessBlock(pfrom, &block, fProcessOK);
                }
                else
                {
                    AskForBlockCopy(pfrom);
                    printf("ProcessMessage(): could not set best chain with block\n");
                    printf("  staker: %u\n  Queue: %s\n",
                           block.nStakerID,
                           pregistryTemp->GetQueueAsString().c_str());
                    return false;
                }
                fCheck = false;
            }
            // Find where the block's branch leaves the main chain, so its
            // length can be checked below. The walk above covers only
            // heights above the best block, where no block is in the main
            // chain, so it never finds the fork. Without this, a branch of
            // any length below the best height was accepted, and checking
            // each of its blocks replayed the registry from before the fork.
            if (fCheck && !pmemIndexFork)
            {
                for (pmemIndex = pmemIndexPrev;
                     pmemIndex;
                     pmemIndex = pmemIndex->pprev)
                {
                    if (pmemIndex->IsInMainChain())
                    {
                        pmemIndexFork = pmemIndex;
                        break;
                    }
                }
            }
        }
        if (fCheck)
        {
            // If block belongs to a fork, ensure it is not too long.
            if (CheckForkTooLong(pmemIndexFork, &block))
            {
                block.DoS(100, error("ProcessMessage() : fork too long"));
            }
            else
            {
                // Check nonsequential/orphan blocks as much as possible
                // to mitigate certain types of spam attacks.
                // A qPoS block can only fully validate if the registry is synced
                // with the block's immediate predecessor.
                // This full validation happens uppon connecting the block.
                printf("Processing block just check:\n"
                          "  This: %d  %s\n  Best: %d %s\n",
                       block.nHeight, block.GetHash().ToString().c_str(),
                       nBestHeight, hashBestChain.ToString().c_str());
                ProcessBlock(pfrom, &block, fProcessOK, false, true);
            }
        }

        // TODO: should this be recursive somehow?
        if (fProcessOK)
        {
            mapAlreadyAskedFor.erase(inv);
        }
        else if (pregistryMain->ShouldRollback())
        {
            if (Rollback())
            {
                // If the block belongs to fork, this rollback may have
                //    changed the length of the fork. Although the length
                //    wouldn't change by much, the fairest way to continue
                //    is simply to recheck the fork length.
                if (CheckForkTooLong(pmemIndexFork, &block))
                {
                    block.DoS(100, error("ProcessMessage() : fork too long"));
                }
                else
                {
                    if ((GetFork(block.nHeight) < XST_FORKQPOS) ||
                        (block.nHeight == (nBestHeight + 1)))
                    {
                        printf("Processing block fully (rolled back)\n");
                        ProcessBlock(pfrom, &block, fProcessOK);
                    }
                    else
                    {
                        printf("Processing block just check (rolled back)\n");
                        ProcessBlock(pfrom, &block, fProcessOK, false, true);
                    }
                    if (fProcessOK)
                    {
                        mapAlreadyAskedFor.erase(inv);
                    }
                }
            }
            else
            {
                // this should never happen
                throw runtime_error(
                        "ProcessMessage(): TSNH ERROR: couldn't roll back");
            }
        }

        if (block.nDoS)
        {
            pfrom->Misbehaving(block.nDoS);
        }

        if (pfrom->nOrphans > 2 * chainParams.GETBLOCKS_LIMIT)
        {
            printf("Node has exceeded max net init download orphans.\n");
            pfrom->Misbehaving(100);
        }
    }

    else if (strCommand == "getaddr")
    {
        pfrom->vAddrToSend.clear();
        vector<CAddress> vAddr = addrman.GetAddr();
        BOOST_FOREACH(const CAddress &addr, vAddr)
            pfrom->PushAddress(addr);
    }

    else if (strCommand == "mempool")
    {
        vector<uint256> vtxid;
        mempool.queryHashes(vtxid);
        vector<CInv> vInv;
        for (unsigned int i = 0; i < vtxid.size(); i++) {
            CInv inv(MSG_TX, vtxid[i]);
            vInv.push_back(inv);
            if (i == (chainParams.MAX_INV_SZ - 1))
                    break;
        }
        if (vInv.size() > 0)
            pfrom->PushMessage("inv", vInv);
    }

    else if (strCommand == "checkorder")
    {
        uint256 hashReply;
        vRecv >> hashReply;

        if (!GetBoolArg("-allowreceivebyip"))
        {
            pfrom->PushMessage("reply", hashReply, (int)2, string(""));
            return true;
        }

        CWalletTx order;
        vRecv >> order;

        /// we have a chance to check the order here

        // Keep giving the same key to the same ip until they use it
        if (!mapReuseKey.count(pfrom->addr))
            pwalletMain->GetKeyFromPool(mapReuseKey[pfrom->addr], true);

        // Send back approval of order and pubkey to use
        CScript scriptPubKey;
        scriptPubKey << mapReuseKey[pfrom->addr] << OP_CHECKSIG;
        pfrom->PushMessage("reply", hashReply, (int)0, scriptPubKey);
    }

    else if (strCommand == "reply")
    {
        uint256 hashReply;
        vRecv >> hashReply;

        CRequestTracker tracker;
        {
            LOCK(pfrom->cs_mapRequests);
            map<uint256, CRequestTracker>::iterator mi = pfrom->mapRequests.find(hashReply);
            if (mi != pfrom->mapRequests.end())
            {
                tracker = (*mi).second;
                pfrom->mapRequests.erase(mi);
            }
        }
        if (!tracker.IsNull())
            tracker.fn(tracker.param1, vRecv);
    }

    else if (strCommand == "ping")
    {
        if (pfrom->nVersion > BIP0031_VERSION)
        {
            uint64_t nonce = 0;
            vRecv >> nonce;
            // Echo the message back with the nonce. This allows for two useful features:
            //
            // 1) A remote node can quickly check if the connection is operational
            // 2) Remote nodes can measure the latency of the network thread. If this node
            //    is overloaded it won't respond to pings quickly and the remote node can
            //    avoid sending us more work, like chain download requests.
            //
            // The nonce stops the remote getting confused between different pings: without
            // it, if the remote node sends a ping once per second and this node takes 5
            // seconds to respond to each, the 5th ping the remote sends would appear to
            // return very quickly.
            pfrom->PushMessage("pong", nonce);
        }
    }

    else if (strCommand == "alert")
    {
        CAlert alert;
        vRecv >> alert;

        uint256 alertHash = alert.GetHash();
        if (pfrom->setKnown.count(alertHash) == 0)
        {
            if (alert.ProcessAlert())
            {
                // Relay
                pfrom->setKnown.insert(alertHash);
                {
                    LOCK(cs_vNodes);
                    BOOST_FOREACH(CNode* pnode, vNodes)
                        alert.RelayTo(pnode);
                }
            }
            else {
                // Small DoS penalty so peers that send us lots of
                // duplicate/expired/invalid-signature/whatever alerts
                // eventually get banned.
                // This isn't a Misbehaving(100) (immediate ban) because the
                // peer might be an older or different implementation with
                // a different signature key, etc.
                pfrom->Misbehaving(10);
            }
        }
    }


    else
    {
        // Ignore unknown commands for extensibility
    }

    // Update the last seen time for this node's address
    if (pfrom->fNetworkNode)
    {
        if (strCommand == "version" || strCommand == "addr" ||
            strCommand == "inv" || strCommand == "getdata" ||
            strCommand == "ping")
        {
            AddressCurrentlyConnected(pfrom->addr);
        }
        if (strCommand != "getblocks" && strCommand != "getheaders" &&
            strCommand != "getdata" && strCommand != "block")
        {
            // Get blocks at a polite rate if it seems we are falling behind.
            int64_t nTimeNow = GetTime();
            if (((pfrom->nVersion < NOBLKS_VERSION_START) ||
                 (pfrom->nVersion >= NOBLKS_VERSION_END))       &&
                ((nTimeNow - pindexBest->nTime) > 720)          &&
                ((nTimeNow - nTimeLastPushGetBlocks) > 60))
            {
                pfrom->PushGetBlocks(pmemIndexBest, uint256(0));
                nTimeLastPushGetBlocks = GetTime();
            }
        }
    }


    return true;
}

bool ProcessMessages(CNode* pfrom)
{
    CDataStream& vRecv = pfrom->vRecv;
    if (vRecv.empty()) {
        if (fDebugNet)
        {
            // printf("ProcessMessages: %s [empty]\n",
            //         pfrom->addr.ToString().c_str());
            printf("|");
        }
        return true;
    }
    else if (fDebugNet)
    {
        {
            printf(("ProcessMessages():\n"
                    "  addr: %s\n  addrName: %s\n  addrLocal: %s\n"),
                   pfrom->addr.ToString().c_str(),
                   pfrom->addrName.c_str(),
                   pfrom->addrLocal.ToString().c_str());
        }
    }


    ////////////////////////
    // Message format     //
    //  (4) message start //
    //  (12) command      //
    //  (4) size          //
    //  (4) checksum      //
    //  (x) data          //
    ////////////////////////
    LOOP
    {
        vRecv.nVersion = pfrom->nVersion;

        // Don't bother if send buffer is too full to respond anyway
        if (pfrom->vSend.size() >= SendBufferSize())
        {
            break;
        }

        // Scan for message start
        CDataStream::iterator pstart = search(vRecv.begin(),
                                              vRecv.end(),
                                              BEGIN(pchMessageStart),
                                              END(pchMessageStart));
        int nHeaderSize = vRecv.GetSerializeSize(CMessageHeader());
        if (vRecv.end() - pstart < nHeaderSize)
        {
            if ((int) vRecv.size() > nHeaderSize)
            {
                printf("\n\nPROCESSMESSAGE MESSAGESTART NOT FOUND\n\n");
                vRecv.erase(vRecv.begin(), vRecv.end() - nHeaderSize);
            }
            break;
        }
        if (pstart - vRecv.begin() > 0)
        {
            printf("\n\nPROCESSMESSAGE SKIPPED %" PRIpdd " BYTES\n\n",
                   pstart - vRecv.begin());
        }
        vRecv.erase(vRecv.begin(), pstart);

        // Read header
        vector<char> vHeaderSave(vRecv.begin(), vRecv.begin() + nHeaderSize);
        CMessageHeader hdr;
        vRecv >> hdr;
        if (!hdr.IsValid())
        {
            printf("\n\nPROCESSMESSAGE: ERRORS IN HEADER %s\n\n\n",
                   hdr.GetCommand().c_str());
            continue;
        }
        string strCommand = hdr.GetCommand();
        if (fDebugNet)
        {
            printf("ProcessMessages: %s [%s]\n",
                   pfrom->addrName.c_str(),
                   strCommand.c_str());
        }

        // Message size
        unsigned int nMessageSize = hdr.nMessageSize;
        if (nMessageSize > MAX_SIZE)
        {
            printf("ProcessMessages(%s, %u bytes) : nMessageSize > MAX_SIZE\n",
                   strCommand.c_str(),
                   nMessageSize);
            continue;
        }
        if (nMessageSize > vRecv.size())
        {
            // Rewind and wait for rest of message
            vRecv.insert(vRecv.begin(),
                         vHeaderSave.begin(),
                         vHeaderSave.end());
            break;
        }

        // Checksum
        uint256 hash = Hash(vRecv.begin(), vRecv.begin() + nMessageSize);
        unsigned int nChecksum = 0;
        memcpy(&nChecksum, &hash, sizeof(nChecksum));
        if (nChecksum != hdr.nChecksum)
        {
            printf("ProcessMessages(%s, %u bytes) : CHECKSUM ERROR "
                   "nChecksum=%08x hdr.nChecksum=%08x\n",
                   strCommand.c_str(),
                   nMessageSize,
                   nChecksum,
                   hdr.nChecksum);
            continue;
        }

        // Copy message to its own buffer
        CDataStream vMsg(vRecv.begin(),
                         vRecv.begin() + nMessageSize,
                         vRecv.nType,
                         vRecv.nVersion);

        try
        {
            vRecv.ignore(nMessageSize);
        }
        catch (ios_base::failure& e)
        {
            // can only be end of data, should cause failure in processing
            // below
            printf("ProcessMessages() : Exception '%s' caught, caused by "
                   "unexpectedly reaching end of buffer\n",
                   e.what());
        }

        // Process message
        bool fRet = false;
        try
        {
            {
                LOCK(cs_main);
                fRet = ProcessMessage(pfrom, strCommand, vMsg);
            }
            if (fShutdown)
            {
                return true;
            }
        }
        catch (ios_base::failure& e)
        {
            if (strstr(e.what(), "end of data"))
            {
                // Allow exceptions from under-length message on vRecv
                printf("ProcessMessages(%s, %u bytes) : Exception '%s' "
                       "caught, normally caused by a message being shorter "
                       "than its inferred length\n",
                       strCommand.c_str(),
                       nMessageSize,
                       e.what());
            }
            else if (strstr(e.what(), "size too large"))
            {
                // Allow exceptions from over-long size
                printf(
                    "ProcessMessages(%s, %u bytes) : Exception '%s' caught\n",
                    strCommand.c_str(),
                    nMessageSize,
                    e.what());
            }
            else
            {
                PrintExceptionContinue(&e, "ProcessMessages()");
            }
            pfrom->Misbehaving(33);
        }
        catch (exception& e)
        {
            PrintExceptionContinue(&e, "ProcessMessages()");
        }
        catch (...)
        {
            PrintExceptionContinue(NULL, "ProcessMessages()");
        }

        if (!fRet)
        {
            printf("ProcessMessage(command: \"%s\", %u bytes) FAILED\n",
                   strCommand.c_str(),
                   nMessageSize);
            printf(("  addr: %s\n  addrName: %s\n  addrLocal: %s\n"),
                   pfrom->addr.ToString().c_str(),
                   pfrom->addrName.c_str(),
                   pfrom->addrLocal.ToString().c_str());
        }
    }

    vRecv.Compact();
    return true;
}


bool SendMessages(CNode* pto, bool fSendTrickle)
{
    TRY_LOCK(cs_main, lockMain);
    if (lockMain) {
        // Don't send anything until we get their version message
        if (pto->nVersion == 0)
        {
            return true;
        }

        pto->vSend.nVersion = pto->nVersion;

        // Keep-alive ping. We send a nonce of zero because we don't use it anywhere
        // right now.
        if (pto->nLastSend && GetTime() - pto->nLastSend > 30 * 60 && pto->vSend.empty()) {
            uint64_t nonce = 0;
            if (pto->nVersion > BIP0031_VERSION)
                pto->PushMessage("ping", nonce);
            else
                pto->PushMessage("ping");
        }

        // Resend wallet transactions that haven't gotten in a block yet
        ResendWalletTransactions();

        // Address refresh broadcast
        static int64_t nLastRebroadcast;
        if (!IsInitialBlockDownload() && (GetTime() - nLastRebroadcast > 24 * 60 * 60))
        {
            {
                LOCK(cs_vNodes);
                BOOST_FOREACH(CNode* pnode, vNodes)
                {
                    // Periodically clear setAddrKnown to allow refresh broadcasts
                    if (nLastRebroadcast)
                        pnode->setAddrKnown.clear();

                    // Rebroadcast our address
                    if (true)
                    {
                        CAddress addr = GetLocalAddress(&pnode->addr);
                        if (addr.IsRoutable())
                            pnode->PushAddress(addr);
                    }
                }
            }
            nLastRebroadcast = GetTime();
        }

        //
        // Message: addr
        //
        if (fSendTrickle)
        {
            vector<CAddress> vAddr;
            vAddr.reserve(pto->vAddrToSend.size());
            BOOST_FOREACH (const CAddress& addr, pto->vAddrToSend)
            {
                // returns true if wasn't already contained in the set
                if (pto->setAddrKnown.insert(addr).second)
                {
                    vAddr.push_back(addr);
                    // receiver rejects addr messages larger than 1000
                    if (vAddr.size() >= 1000)
                    {
                        pto->PushMessage("addr", vAddr);
                        vAddr.clear();
                    }
                }
            }
            pto->vAddrToSend.clear();
            if (!vAddr.empty())
            {
                pto->PushMessage("addr", vAddr);
            }
        }


        //
        // Message: inventory
        //
        vector<CInv> vInv;
        vector<CInv> vInvWait;
        {
            LOCK(pto->cs_inventory);
            vInv.reserve(pto->vInventoryToSend.size());
            vInvWait.reserve(pto->vInventoryToSend.size());
            BOOST_FOREACH(const CInv& inv, pto->vInventoryToSend)
            {
                if (pto->setInventoryKnown.count(inv))
                    continue;

                // trickle out tx inv to protect privacy
                if (inv.type == MSG_TX && !fSendTrickle)
                {
                    // 1/4 of tx invs blast to all immediately
                    static uint256 hashSalt;
                    if (hashSalt == 0)
                        hashSalt = GetRandHash();
                    uint256 hashRand = inv.hash ^ hashSalt;
                    hashRand = Hash(BEGIN(hashRand), END(hashRand));
                    bool fTrickleWait = ((hashRand & 3) != 0);

                    // always trickle our own transactions
                    if (!fTrickleWait)
                    {
                        CWalletTx wtx;
                        if (GetTransaction(inv.hash, wtx))
                            if (wtx.fFromMe)
                                fTrickleWait = true;
                    }

                    if (fTrickleWait)
                    {
                        vInvWait.push_back(inv);
                        continue;
                    }
                }

                // returns true if wasn't already contained in the set
                if (pto->setInventoryKnown.insert(inv).second)
                {
                    vInv.push_back(inv);
                    if (vInv.size() >= 1000)
                    {
                        pto->PushMessage("inv", vInv);
                        vInv.clear();
                    }
                }
            }
            pto->vInventoryToSend = vInvWait;
        }
        if (!vInv.empty())
            pto->PushMessage("inv", vInv);


        //
        // Message: getdata
        //
        vector<CInv> vGetData;
        int64_t nNow = GetTime() * 1000000;
        CTxDB txdb("r");
        while (!pto->mapAskFor.empty())
        {
            int64_t nRequestTime = (*pto->mapAskFor.begin()).first;
            const CInv& inv = (*pto->mapAskFor.begin()).second;

            if (nRequestTime > nNow)
            {
                if (fDebugNet)
                {
                    printf("first getdata of %s request for future "
                           "(%s > %s)\n   %s\n",
                           pto->addrName.c_str(),
                           DateTimeStrFormat("%H:%M:%S",
                                             nRequestTime/1000000).c_str(),
                           DateTimeStrFormat("%H:%M:%S",
                                             nNow/1000000).c_str(),
                           inv.ToString().c_str());
                }
                break;
            }

            if (AlreadyHave(txdb, inv))
            {
                if (fDebugNet)
                {
                    printf("already have %s\n",
                           inv.ToString().c_str());
                }
            }
            else
            {
                if (fDebugNet)
                {
                    printf("sending getdata to %s:\n   %s\n",
                           pto->addrName.c_str(),
                           inv.ToString().c_str());
                }
                vGetData.push_back(inv);
                if (vGetData.size() >= 1000)
                {
                    pto->PushMessage("getdata", vGetData);
                    vGetData.clear();
                }
                mapAlreadyAskedFor[inv] = nNow;
            }
            pto->mapAskFor.erase(pto->mapAskFor.begin());
        }
        if (!vGetData.empty())
            pto->PushMessage("getdata", vGetData);
    }
    return true;
}





//////////////////////////////////////////////////////////////////////////////
//
// StealthMinter
//

#ifdef WITH_MINER

int static FormatHashBlocks(void* pbuffer, unsigned int len)
{
    unsigned char* pdata = (unsigned char*)pbuffer;
    unsigned int blocks = 1 + ((len + 8) / 64);
    unsigned char* pend = pdata + 64 * blocks;
    memset(pdata + len, 0, 64 * blocks - len);
    pdata[len] = 0x80;
    unsigned int bits = len * 8;
    pend[-1] = (bits >> 0) & 0xff;
    pend[-2] = (bits >> 8) & 0xff;
    pend[-3] = (bits >> 16) & 0xff;
    pend[-4] = (bits >> 24) & 0xff;
    return blocks;
}

static const unsigned int pSHA256InitState[8] =
                              {0x6a09e667, 0xbb67ae85,
                               0x3c6ef372, 0xa54ff53a,
                               0x510e527f, 0x9b05688c,
                               0x1f83d9ab, 0x5be0cd19};

void SHA256Transform(void* pstate, void* pinput, const void* pinit)
{
    SHA256_CTX ctx;
    unsigned char data[64];

    SHA256_Init(&ctx);

    for (int i = 0; i < 16; i++)
        ((uint32_t*)data)[i] = ByteReverse(((uint32_t*)pinput)[i]);

    for (int i = 0; i < 8; i++)
        ctx.h[i] = ((uint32_t*)pinit)[i];

    SHA256_Update(&ctx, data, sizeof(data));
    for (int i = 0; i < 8; i++)
        ((uint32_t*)pstate)[i] = ctx.h[i];
}

#endif  /* WITH_MINER */


// Some explaining would be appreciated
class COrphan
{
public:
    CTransaction* ptx;
    set<uint256> setDependsOn;
    double dPriority;
    double dFeePerKb;
    Feework feework;

    COrphan(CTransaction* ptxIn)
    {
        ptx = ptxIn;
        dPriority = dFeePerKb = 0;
    }

    void print() const
    {
        printf("COrphan(hash=%s, dPriority=%.1f, dFeePerKb=%.1f)\n",
               ptx->GetHash().ToString().c_str(), dPriority, dFeePerKb);
        BOOST_FOREACH(uint256 hash, setDependsOn)
            printf("   setDependsOn %s\n", hash.ToString().c_str());
    }
};


uint64_t nLastBlockTx = 0;
uint64_t nLastBlockSize = 0;
int64_t nLastCoinStakeSearchInterval = 0;

// We want to sort transactions by priority and fee.
// Positions: 0:priority, 1:fee per kb, 2:feework, 3:the tx
typedef boost::tuple<double, double, Feework, CTransaction*> TxPriority;

class TxPriorityCompare
{
    bool byFee;
public:
    TxPriorityCompare(bool _byFee) : byFee(_byFee) { }
    bool operator()(const TxPriority& a, const TxPriority& b)
    {
        if (byFee)
        {
            if (a.get<1>() == b.get<1>())
                return a.get<0>() < b.get<0>();
            return a.get<1>() < b.get<1>();
        }
        else
        {
            if (a.get<0>() == b.get<0>())
                return a.get<1>() < b.get<1>();
            return a.get<0>() < b.get<0>();
        }
    }
};

// WARNING: pblockRet is passed in uninitialized
BlockCreationResult CreateNewBlock(CWallet* pwallet,
                                   ProofTypes fTypeOfProof,
                                   AUTO_PTR<CBlock>& pblockRet)
{
    bool fProofOfStake;
    bool fQuantumPoS;

    switch (fTypeOfProof)
    {
        case PROOFTYPE_POW:
            fProofOfStake = false;
            fQuantumPoS = false;
            break;
        case PROOFTYPE_POS:
            fProofOfStake = true;
            fQuantumPoS = false;
            break;
        case PROOFTYPE_QPOS:
            fQuantumPoS = true;
            fProofOfStake = false;
            break;
        default:
            printf ("CreateNewBlock(): No such type of proof\n");
            return BLOCKCREATION_PROOFTYPE_FAIL;
    }

    CReserveKey reservekey(pwallet);

    CBlockMemIndex* pmemIndexPrev = pmemIndexBest;
    CDiskBlockIndex diskIndexPrev;
    ReadDiskBlockIndex("CreateNewBlock", pmemIndexPrev, diskIndexPrev);

    // height of new block
    int nHeight = diskIndexPrev.nHeight + 1;
    int nFork = GetFork(nHeight);

    if (fQuantumPoS)
    {
        if (pregistryMain->IsInReplayMode())
        {
            return BLOCKCREATION_QPOS_IN_REPLAY;
        }

        unsigned int nID;
        unsigned int nTime;
        bool fShould = pregistryMain->GetIDForCurrentTime(pindexBest, nID, nTime);
        if (nID == 0)
        {
            // this should rarely happen, and never when not in replay
            printf("CreateNewBlock(): TSRH Registry failed with 0 ID\n");
            return BLOCKCREATION_REGISTRY_FAIL;
        }
        if (!fShould)
        {
            return BLOCKCREATION_QPOS_BLOCK_EXISTS;
        }

        CPubKey pubkey;
        if (!pregistryMain->GetDelegateKey(nID, pubkey))
        {
            return BLOCKCREATION_REGISTRY_FAIL;
        }
        if (!pwallet->HaveKey(pubkey.GetID()))
        {
            return BLOCKCREATION_NOT_CURRENTSTAKER;
        }

        pblockRet->nStakerID = nID;
        pblockRet->nHeight = nHeight;
        pblockRet->nTime = nTime;
    }
    else
    {
        // Create coinbase tx
        CTransaction txNew;
        txNew.vin.resize(1);
        txNew.vin[0].prevout.SetNull();
        txNew.vout.resize(1);
        txNew.vout[0].scriptPubKey << reservekey.GetReservedKey() << OP_CHECKSIG;
        // Add our coinbase tx as first transaction
        pblockRet->vtx.push_back(txNew);
    }

    // Largest block you're willing to create:
    unsigned int nBlockMaxSize = GetArg("-blockmaxsize",
                                        (uint64_t)
                                            chainParams.DEFAULT_BLOCKMAXSIZE);
    // Limit to betweeen 1K and MAX_BLOCK_SIZE-1K for sanity:
    nBlockMaxSize = max((unsigned int) 1000,
                        min((unsigned int) (chainParams.MAX_BLOCK_SIZE - 1000),
                            nBlockMaxSize));

    // How much of the block should be dedicated to high-priority transactions,
    // included regardless of the fees they pay
    unsigned int nBlockPrioritySize = GetArg(
        "-blockprioritysize",
        (uint64_t) chainParams.DEFAULT_BLOCKPRIORITYSIZE);
    nBlockPrioritySize = min(nBlockMaxSize, nBlockPrioritySize);

    // Minimum block size you want to create; block will be filled with free
    // transactions until there are no more or the block reaches this size:
    unsigned int nBlockMinSize = GetArg("-blockminsize",
                                        (uint64_t)
                                            chainParams.DEFAULT_BLOCKMINSIZE);
    nBlockMinSize = min(nBlockMaxSize, nBlockMinSize);

    // Fee-per-kilobyte amount considered the same as "free"
    // Be careful setting this: if you set it to zero then
    // a transaction spammer can cheaply fill blocks using
    // 1-satoshi-fee transactions. It should be set above the real
    // cost to you of processing a transaction.
    int64_t nMinTxFee = chainParams.MIN_TX_FEE;
    if (mapArgs.count("-mintxfee"))
    {
        ParseMoney(mapArgs["-mintxfee"], nMinTxFee);
    }


    // ppcoin: if coinstake available add coinstake tx
    // only initialized at startup

    unsigned int nCoinStakeTime = (unsigned int) GetAdjustedTime();

    if (fProofOfStake)  // attempt to find a coinstake
    {
        static unsigned int nLastCoinStakeSearchTime = (unsigned int) GetAdjustedTime();
        pblockRet->nBits = GetNextTargetRequired(pmemIndexPrev, true);
        CTransaction txCoinStake;

        // Upon XST_FORK006, transactions don't have meaningful timestamps.
        // However to use the logic of this function for now, nCoinStakeTime will
        // be used to hold the block timestamp. Upon XST_FORK006, the block
        // timestamp will be a permanent record of its transaction timestamps.
        if (txCoinStake.HasTimestamp())
        {
            txCoinStake.SetTxTime(nCoinStakeTime);
        }

        unsigned int nSearchTime = nCoinStakeTime; // search to current time
        if (nSearchTime > nLastCoinStakeSearchTime)
        {
            if (pwallet->CreateCoinStake(*pwallet,
                                         pblockRet->nBits,
                                         nSearchTime - nLastCoinStakeSearchTime,
                                         txCoinStake,
                                         nCoinStakeTime))
            {
                unsigned int nTimeMax;
                if (nFork < XST_FORK005)
                {
                    CTxDB txdb("r");
                    nTimeMax = max(diskIndexPrev.GetPastTimeLimit(&txdb) + 1,
                                   (diskIndexPrev.GetBlockTime() -
                                    chainParams.nMaxClockDrift));
                }
                else
                {
                    if (nFork >= XST_FORK006)
                    {
                        pblockRet->nTime = nCoinStakeTime;
                    }
                    nTimeMax = max(pblockRet->GetBlockTime(),
                                   diskIndexPrev.GetBlockTime());
                }

                if (nCoinStakeTime >= nTimeMax)
                {   // make sure coinstake would meet timestamp protocol
                    // as it would be the same as the block timestamp
                    pblockRet->vtx[0].vout[0].SetEmpty();
                    // this test simply marks that assinging tx ntime upon creation
                    //        will be eliminated in the future
                    if (pblockRet->vtx[0].HasTimestamp())
                    {
                        pblockRet->vtx[0].SetTxTime(nCoinStakeTime);
                    }
                    pblockRet->vtx.push_back(txCoinStake);
                }
            }
            nLastCoinStakeSearchInterval = nSearchTime - nLastCoinStakeSearchTime;
            nLastCoinStakeSearchTime = nSearchTime;
        }
    }


    if (!fQuantumPoS)
    {
        pblockRet->nBits = GetNextTargetRequired(pmemIndexPrev,
                                                 pblockRet->IsProofOfStake());
    }

    // Collect memory pool transactions into the block
    int64_t nFees = 0;
    {
        LOCK2(cs_main, mempool.cs);
        CBlockMemIndex* pmemIndexLatest = pmemIndexBest;
        CTxDB txdb("r");
        CDiskBlockIndex diskIndexLatest;
        ReadDiskBlockIndex("CreateNewBlock",
                           pmemIndexLatest,
                           diskIndexLatest,
                           &txdb);

        // Priority order to process transactions
        list<COrphan> vOrphan; // list memory doesn't move
        map<uint256, vector<COrphan*> > mapDependers;

        // This vector will be sorted into a priority queue:
        vector<TxPriority> vecPriority;
        vecPriority.reserve(mempool.mapTx.size());
        for (map<uint256, CTransaction>::iterator mi = mempool.mapTx.begin();
             mi != mempool.mapTx.end();
             ++mi)
        {
            CTransaction& tx = (*mi).second;
            if (tx.IsCoinBase() || tx.IsCoinStake() || !tx.IsFinal())
            {
                continue;
            }

            COrphan* porphan = NULL;
            double dPriority = 0;
            int64_t nTotalIn = 0;
            bool fMissingInputs = false;
            BOOST_FOREACH(const CTxIn& txin, tx.vin)
            {
                // Read prev transaction
                CTransaction txPrev;
                CTxIndex txindex;
                if (!txPrev.ReadFromDisk(txdb, txin.prevout, txindex))
                {
                    // This should never happen; all transactions in the memory
                    // pool should connect to either transactions in the chain
                    // or other transactions in the memory pool.
                    if (!mempool.mapTx.count(txin.prevout.hash))
                    {
                        printf("ERROR: TSNH mempool transaction missing input\n");
                        if (fDebug)
                        {
                            assert("mempool transaction missing input" == 0);
                        }
                        fMissingInputs = true;
                        if (porphan)
                        {
                            vOrphan.pop_back();
                        }
                        break;
                    }

                    // Has to wait for dependencies
                    if (!porphan)
                    {
                        // Use list for automatic deletion
                        vOrphan.push_back(COrphan(&tx));
                        porphan = &vOrphan.back();
                    }
                    mapDependers[txin.prevout.hash].push_back(porphan);
                    porphan->setDependsOn.insert(txin.prevout.hash);
                    nTotalIn += mempool.mapTx[txin.prevout.hash].vout[txin.prevout.n].nValue;
                    continue;
                }
                int64_t nValueIn = txPrev.vout[txin.prevout.n].nValue;
                nTotalIn += nValueIn;

                int nConf = txindex.GetDepthInMainChain();
                dPriority += (double)nValueIn * nConf;
            }
            if (fMissingInputs)
            {
                continue;
            }

            nTotalIn += tx.GetClaimIn();

            // Priority is sum(valuein * age) / txsize
            unsigned int nTxSize = ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION);
            dPriority /= nTxSize;

            // This is a more accurate fee-per-kilobyte than is used by the client code, because the
            // client code rounds up the size to the nearest 1K. That's good, because it gives an
            // incentive to create smaller transactions.
            double dFeePerKb =  double(nTotalIn-tx.GetValueOut()) / (double(nTxSize)/1000.0);

            // We can prioritize feeless transactions with a fee per kb facsimile.
            // This means that a money fee transaction could add feework
            // to bump its priority under times of high demand,
            // not that there seems to be anything wrong with that.
            Feework feework;
            feework.bytes = nTxSize;
            if (tx.CheckFeework(feework, false, bfrFeeworkValidator, pmemIndexBest,
                                1, GMF_BLOCK, true, true))
            {
                if (feework.IsOK())
                {
                    dFeePerKb += double(feework.GetDiff()) /
                                 (double(nTxSize) / 1000.0);
                    if (fDebugFeeless)
                    {
                       printf("CreateNewBlock(): feework\n   %s\n%s\n",
                              tx.GetHash().ToString().c_str(),
                              feework.ToString("      ").c_str());
                    }
                }
            }
            else
            {
                continue;
            }

            if (porphan)
            {
                porphan->dPriority = dPriority;
                porphan->dFeePerKb = dFeePerKb;
                porphan->feework = feework;
            }
            else
            {
                vecPriority.push_back(TxPriority(dPriority, dFeePerKb,
                                                 feework, &(*mi).second));
            }
        }

        // Collect transactions into block
        map<uint256, CTxIndex> mapTestPool;
        uint64_t nBlockSize = 1000;
        uint64_t nBlockTx = 0;
        int nBlockSigOps = 100;
        bool fSortedByFee = (nBlockPrioritySize <= 0);

        TxPriorityCompare comparer(fSortedByFee);
        make_heap(vecPriority.begin(), vecPriority.end(), comparer);

        while (!vecPriority.empty())
        {
            // Take highest priority transaction off the priority queue:
            double dPriority = vecPriority.front().get<0>();
            double dFeePerKb = vecPriority.front().get<1>();
            Feework feework = vecPriority.front().get<2>();
            CTransaction& tx = *(vecPriority.front().get<3>());

            pop_heap(vecPriority.begin(), vecPriority.end(), comparer);
            vecPriority.pop_back();

            // Size limits
            unsigned int nTxSize = ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION);
            if (nBlockSize + nTxSize >= nBlockMaxSize)
            {
                continue;
            }

            // Legacy limits on sigOps:
            unsigned int nTxSigOps = tx.GetLegacySigOpCount();
            if (nBlockSigOps + nTxSigOps >= chainParams.MAX_BLOCK_SIGOPS)
            {
                continue;
            }

            // Timestamp limit
            if (tx.HasTimestamp())
            {
                if ( (tx.GetTxTime() > GetAdjustedTime()) ||
                     ( pblockRet->IsProofOfStake() &&
                       (pblockRet->vtx[1].HasTimestamp()) &&
                       (tx.GetTxTime() > pblockRet->vtx[1].GetTxTime()) ) )
                {
                    continue;
                }
            }

            // ppcoin: simplify transaction fee - allow free = false
            int64_t nMinFee = tx.GetMinFee(nBlockSize, GMF_BLOCK);

            // Skip low fee transactions.
            // This appears to be a pointless vestigal test because
            // the mempool should reject low fee transactions.
            if (dFeePerKb < nMinTxFee)
            {
                continue;
            }

            // Prioritize by fee once past the priority size or we run out of high-priority
            // transactions:
            if (!fSortedByFee &&
                ((nBlockSize + nTxSize >= nBlockPrioritySize) || (dPriority < COIN * 144 / 250)))
            {
                fSortedByFee = true;
                comparer = TxPriorityCompare(fSortedByFee);
                make_heap(vecPriority.begin(), vecPriority.end(), comparer);
            }

            // Connecting shouldn't fail due to dependency on other memory pool transactions
            // because we're already processing them in order of dependency
            map<uint256, CTxIndex> mapTestPoolTmp(mapTestPool);
            MapPrevTx mapInputs;
            bool fInvalid;
            if (!tx.FetchInputs(txdb, mapTestPoolTmp, false, true, mapInputs, fInvalid))
            {
                continue;
            }

            vector<QPTxDetails> vDeetsToCheck;
            // use prev block hash for lack of any alternative
            tx.GetQPTxDetails(*pmemIndexBest->phashBlock, vDeetsToCheck);
            if (!vDeetsToCheck.empty())
            {
                map<string, qpos_purchase> mapPurchasesUnused;
                map<unsigned int, vector<qpos_setkey> > mapSetKeysUnused;
                map<CPubKey, vector<qpos_claim> > mapClaimsUnused;
                map<unsigned int, vector<qpos_setmeta> > mapSetMetasUnused;
                vector<QPTxDetails> vDeetsUnused;
                if (!tx.CheckQPoS(pregistryMain,
                                  mapInputs,
                                  GetTime(),
                                  vDeetsToCheck,
                                  pindexBest,
                                  mapPurchasesUnused,
                                  mapSetKeysUnused,
                                  mapClaimsUnused,
                                  mapSetMetasUnused,
                                  vDeetsUnused))
                {
                    printf("CreateNewBlock(): check qPoS failed, skipping:\n  %s\n",
                           tx.GetHash().ToString().c_str());
                    continue;
                }
            }

            // FIXME: this will be unnecessary after FORK_PURCHASE3
            map<string, qpos_purchase> mapPurchases;
            uint32_t N = static_cast<uint32_t>(
                            pregistryMain->GetNumberQualified());
            int64_t nPrice = GetStakerPrice(N,
                                            pindexBest->nMoneySupply,
                                            nFork);
            if (!tx.CheckPurchases(pregistryMain, nPrice, mapPurchases))
            {
                printf("CreateNewBlock(): purchase failed, skipping:\n  %s\n",
                       tx.GetHash().ToString().c_str());
                continue;
            }
            bool fSkip = false;
            BOOST_FOREACH(const PAIRTYPE(string, qpos_purchase)& item,
                          mapPurchases)
            {
                string strUnused;
                if (!pregistryMain->AliasIsAvailable(item.first, strUnused))
                {
                    // this shouldn't happen normally
                    printf("CreateNewBlock(): TSHN alias %s unavailable, "
                              "skipping\n  %s\n",
                           item.first.c_str(),
                           tx.GetHash().ToString().c_str());
                    fSkip = true;
                    break;
                }

            }
            if (fSkip)
            {
                continue;
            }
            // end of FIXME
            map<string, qpos_purchase>::const_iterator kt;
            int64_t nValuePurchases = 0;
            for (kt = mapPurchases.begin(); kt != mapPurchases.end(); ++kt)
            {
                nValuePurchases += kt->second.value;
            }

            qpos_claim claim;
            if (!tx.CheckClaim(pregistryMain, mapInputs, claim))
            {
                printf("CreateNewBlock(): claim failed, skipping:\n  %s\n",
                       tx.GetHash().ToString().c_str());
                continue;
            }

            int64_t nTxFees = tx.GetValueIn(mapInputs) - tx.GetValueOut();
            if (nTxFees < nMinFee)
            {
                if (!feework.IsOK())
                {
                    continue;
                }
            }

            nTxSigOps += tx.GetP2SHSigOpCount(mapInputs);
            if (nBlockSigOps + nTxSigOps >= chainParams.MAX_BLOCK_SIGOPS)
            {
                continue;
            }

            if (!tx.ConnectInputs(txdb,
                                  mapInputs,
                                  mapTestPoolTmp,
                                  CDiskTxPos(1, 1, 1),
                                  pmemIndexLatest,
                                  false,
                                  true,
                                  STANDARD_SCRIPT_VERIFY_FLAGS,
                                  nValuePurchases,
                                  claim.value,
                                  feework))
            {
                continue;
            }
            mapTestPoolTmp[tx.GetHash()] = CTxIndex(CDiskTxPos(1, 1, 1),
                                                    tx.vout.size());
            swap(mapTestPool, mapTestPoolTmp);

            // Added
            pblockRet->vtx.push_back(tx);
            nBlockSize += nTxSize;
            ++nBlockTx;
            nBlockSigOps += nTxSigOps;
            nFees += nTxFees;

            if (fDebug && GetBoolArg("-printpriority"))
            {
                printf("priority %.1f feeperkb %.1f txid %s\n",
                       dPriority, dFeePerKb, tx.GetHash().ToString().c_str());
            }

            // Add transactions that depend on this one to the priority queue
            uint256 hash = tx.GetHash();
            if (mapDependers.count(hash))
            {
                BOOST_FOREACH(COrphan* porphan, mapDependers[hash])
                {
                    if (!porphan->setDependsOn.empty())
                    {
                        porphan->setDependsOn.erase(hash);
                        if (porphan->setDependsOn.empty())
                        {
                            vecPriority.push_back(TxPriority(porphan->dPriority,
                                                             porphan->dFeePerKb,
                                                             porphan->feework,
                                                             porphan->ptx));
                            push_heap(vecPriority.begin(),
                                      vecPriority.end(),
                                      comparer);
                        }
                    }
                }
            }
        }

        nLastBlockTx = nBlockTx;
        nLastBlockSize = nBlockSize;

        if (fDebug && GetBoolArg("-printpriority"))
        {
            printf("CreateNewBlock(): total size %" PRIu64 "\n", nBlockSize);
        }

        if (pblockRet->IsProofOfWork())
        {
            pblockRet->vtx[0].vout[0].nValue = GetProofOfWorkReward(nHeight,
                                                                    nFees);
        }

        // Fill in header
        pblockRet->hashPrevBlock = diskIndexLatest.GetBlockHash();
        if (pblockRet->IsProofOfStake())
        {
            pblockRet->nTime = nCoinStakeTime;
        }
        if (nFork < XST_FORK006)
        {
            CTxDB txdb("r");
            pblockRet->nTime = max(diskIndexLatest.GetPastTimeLimit(&txdb) + 1,
                                   pblockRet->GetMaxTransactionTime());
        }
        if (nFork < XST_FORKQPOS)
        {
            CTxDB txdb("r");
            pblockRet->nTime = max(pblockRet->GetBlockTime(),
                                   diskIndexLatest.GetPastTimeLimit(&txdb) + 1);
        }
        else if (nFork < XST_FORK005)
        {
            pblockRet->nTime = max(pblockRet->GetBlockTime(),
                                   (diskIndexLatest.GetBlockTime() -
                                    chainParams.nMaxClockDrift));
        }
        if (pblockRet->IsProofOfWork())
        {
            pblockRet->UpdateTime();
        }
        pblockRet->nNonce = 0;
    }

    return BLOCKCREATION_OK;
}

void IncrementExtraNonce(CBlock* pblock,
                         CBlockIndex* pindexPrev,
                         unsigned int& nExtraNonce)
{
    // Update nExtraNonce
    static uint256 hashPrevBlock;
    if (hashPrevBlock != pblock->hashPrevBlock)
    {
        nExtraNonce = 0;
        hashPrevBlock = pblock->hashPrevBlock;
    }

    ++nExtraNonce;

    // qPoS blocks don't have a coinbase transaction for vtx[0]
    if (!pblock->IsQuantumProofOfStake())
    {
        // Height first in coinbase required for block.version=2
        unsigned int nHeight = pindexPrev->nHeight + 1;
        pblock->vtx[0].vin[0].scriptSig = (CScript() << nHeight
                                                     << CBigNum(nExtraNonce)) +
                                          COINBASE_FLAGS;
        assert(pblock->vtx[0].vin[0].scriptSig.size() <= 100);
    }

    pblock->hashMerkleRoot = pblock->BuildMerkleTree();
}


#ifdef WITH_MINER
void FormatHashBuffers(CBlock* pblock, char* pmidstate, char* pdata, char* phash1)
{
    //
    // Pre-build hash buffers
    //
    struct
    {
        struct unnamed2
        {
            int nVersion;
            uint256 hashPrevBlock;
            uint256 hashMerkleRoot;
            unsigned int nTime;
            unsigned int nBits;
            unsigned int nNonce;
        }
        block;
        unsigned char pchPadding0[64];
        uint256 hash1;
        unsigned char pchPadding1[64];
    }
    tmp;
    memset(&tmp, 0, sizeof(tmp));

    tmp.block.nVersion       = pblock->nVersion;
    tmp.block.hashPrevBlock  = pblock->hashPrevBlock;
    tmp.block.hashMerkleRoot = pblock->hashMerkleRoot;
    tmp.block.nTime          = pblock->nTime;
    tmp.block.nBits          = pblock->nBits;
    tmp.block.nNonce         = pblock->nNonce;

    FormatHashBlocks(&tmp.block, sizeof(tmp.block));
    FormatHashBlocks(&tmp.hash1, sizeof(tmp.hash1));

    // Byte swap all the input buffer
    for (unsigned int i = 0; i < sizeof(tmp)/4; i++)
        ((unsigned int*)&tmp)[i] = ByteReverse(((unsigned int*)&tmp)[i]);

    // Precalc the first half of the first hash, which stays constant
    SHA256Transform(pmidstate, &tmp.block, pSHA256InitState);

    memcpy(pdata, &tmp.block, 128);
    memcpy(phash1, &tmp.hash1, 64);
}
#endif  /* WITH_MINER */

bool CheckWork(CBlock* pblock,
               CWallet& wallet,
               CReserveKey& reservekey,
               const CBlockMemIndex* pmemIndexPrev)
{
    //// debug print
    printf("CheckWork:\n");
    uint256 hash = pblock->GetHash();
    if (pblock->IsQuantumProofOfStake())
    {
        // printf("  new qPoS block found\n  hash: %s\n",
        // hash.GetHex().c_str());
        int64_t nReward = GetQPoSReward(pmemIndexPrev);
        printf("  generated %s\n", FormatMoney(nReward).c_str());
    }
    else
    {
        uint256 hashTarget = CBigNum().SetCompact(pblock->nBits).getuint256();

        if (hash > hashTarget && pblock->IsProofOfWork())
        {
            return error("CheckWork() : proof-of-work not meeting target");
        }

        printf("  new block found\n  hash: %s\ntarget: %s\n",
               hash.GetHex().c_str(),
               hashTarget.GetHex().c_str());
        pblock->print();
        printf("  generated %s\n",
               FormatMoney(pblock->vtx[0].vout[0].nValue).c_str());
    }

    // Found a solution
    {
        LOCK(cs_main);
        if (pblock->hashPrevBlock != hashBestChain)
        {
            return error("CheckWork() : generated block is deadend");
        }

        // Remove key from key pool
        // FIXME: not really necessary for qPoS
        reservekey.KeepKey();

        // Track how many getdata requests this block gets
        {
            LOCK(wallet.cs_wallet);
            wallet.mapRequestCount[pblock->GetHash()] = 0;
        }

        // Process this block the same as if we had received it from
        //    another node.
        // Stakers produce qPoS on contingency, meaning the block can only
        //    fully validate if the registry is synced with the block's
        //    immediate predecessor.
        // This full validation happens uppon connecting the block.
        // Process this block the same as if we had received it from another
        // node.
        bool fProcessOK;
        bool fAccepted = ProcessBlock(NULL,
                                      pblock,
                                      fProcessOK,
                                      false,
                                      false,
                                      true);

        if (!fAccepted)
        {
            return error("CheckWork() : ProcessBlock, block not accepted");
        }
    }
    return true;
}

#ifdef WITH_MINER
void static ThreadStealthMiner(void* parg);
#endif  /* WITH_MINER */

static bool fGenerateXST = false;

#ifdef WITH_MINER
static bool fLimitProcessors = false;
static int nLimitProcessors = -1;
#endif  /* WITH_MINER */

void StealthMinter(CWallet *pwallet, ProofTypes fTypeOfProof)
{
    bool fProofOfWork = false;
    bool fProofOfStake = false;

    uint64_t nSleepInterval = 0;
    switch (fTypeOfProof)
    {
        case PROOFTYPE_POW:
            fProofOfWork = true;
            RenameThread("stealth-pow");
            printf("CPUMinter started for proof-of-work\n");
            break;
        case PROOFTYPE_POS:
            nSleepInterval = 60000;
            fProofOfStake = true;
            RenameThread("stealth-pos");
            printf("CPUMinter started for proof-of-stake\n");
            break;
        default:
            printf("StealthMinter(): bad proof type\n");
            return;
    }

    SetThreadPriority(THREAD_PRIORITY_LOWEST);

    // Each thread has its own key and counter
    CReserveKey reservekey(pwallet);
    unsigned int nExtraNonce = 0;


    while (fGenerateXST || fProofOfStake)
    {
        if (fShutdown)
        {
            return;
        }

        if ((nMaxHeight > 0) && (nBestHeight >= nMaxHeight))
        {
            return;
        }

        // rollbacks mean qPoS can keep producing even with 0 connections
        while (vNodes.empty() || pwallet->IsLocked())
        {
            nLastCoinStakeSearchInterval = 0;
            MilliSleep(1000);
            if (fShutdown)
            {
                return;
            }
            if (!fGenerateXST && !fProofOfStake)
            {
                return;
            }
        }

        while (pindexBest == NULL)
        {
            MilliSleep(1000);
        }

        //
        // Create new block
        //
#ifdef WITH_MINER
        unsigned int nTransactionsUpdatedLast = nTransactionsUpdated;
#endif  /* WITH_MINER */
        CBlockIndex indexPrev = *pindexBest;

        CMapBlockIndex::const_iterator it;
        it = mapBlockIndex.find(indexPrev.GetBlockHash());
        if (it == mapBlockIndex.end())
        {
            throw runtime_error(strprintf(
                "StealthMinter(): TSNH no block index for hash:\n  %s\n",
                indexPrev.GetBlockHash().ToString().c_str()));
        }
        CBlockMemIndex* pmemIndexPrev = it->second;

        int nHeight = indexPrev.nHeight + 1;

        // PoS ends with XST_FORKQPOS, so kill the PoS minter thread
        if (fProofOfStake && (GetFork(nHeight) >= XST_FORKQPOS))
        {
            return;
        }

        // PoW ends with XST_FORK002, so kill any PoW minter thread
        if (fProofOfWork && (GetFork(nHeight) >= XST_FORK002))
        {
            return;
        }

        AUTO_PTR<CBlock> pblock(new CBlock());

        if (!pblock.get())
        {
            return;
        }

        {  // TODO: move PoS to ThreadMessageHandler2
            BlockCreationResult nResult = CreateNewBlock(pwallet,
                                                         fTypeOfProof,
                                                         pblock);

            if (nResult == BLOCKCREATION_INSTANTIATION_FAIL ||
                nResult == BLOCKCREATION_REGISTRY_FAIL)
            {
                if (fDebugBlockCreation)
                {
                    printf("block creation catastrophic fail with \"%s\"\n",
                           DescribeBlockCreationResult(nResult));
                }
                return;
            }

            if (!indexPrev.IsSameAs(pindexBest))
            {
                continue;
            }

            IncrementExtraNonce(pblock.get(), &indexPrev, nExtraNonce);

            if (fProofOfStake)
            {
                // ppcoin: if proof-of-stake block found then process block
                if (pblock->IsProofOfStake())
                {
                    if (!pblock->SignBlock(*pwalletMain, pregistryMain))
                    {
                        continue;
                    }
                    printf("StealthMinter : PoS block found %s\n",
                           pblock->GetHash().ToString().c_str());
                    pblock->print();
                    SetThreadPriority(THREAD_PRIORITY_NORMAL);
                    CheckWork(pblock.get(),
                              *pwalletMain,
                              reservekey,
                              pmemIndexPrev);
                    SetThreadPriority(THREAD_PRIORITY_LOWEST);
                }
            }
        }

        // space blocks better, sleep 1 minute after PoS mint, etc
        MilliSleep(nSleepInterval);
        continue;

/****************************************************************************
 * The following preprocessor conditional block will trigger antivirus for
 * hits similar to "bitcoin miner". It is not compiled by default for XST
 * because PoW ended long ago.
 ****************************************************************************/
#ifdef WITH_MINER
        printf("Running StealthMinter with %" PRIszu " "
               "transactions in block (%u bytes)\n",
               pblock->vtx.size(),
               ::GetSerializeSize(*pblock, SER_NETWORK, PROTOCOL_VERSION));

        //
        // Search
        //
        int64_t nStart = GetTime();
        uint256 hashTarget = CBigNum().SetCompact(pblock->nBits).getuint256();
        uint256 hash;

        LOOP
        {
            hash = pblock->GetHash();
            if (hash <= hashTarget)
            {
                if (!pblock->SignBlock(*pwalletMain, pregistryMain))
                {
                    break;
                }

                SetThreadPriority(THREAD_PRIORITY_NORMAL);

                printf("proof-of-work found \n hash: %s \ntarget: %s\n",
                       hash.GetHex().c_str(),
                       hashTarget.GetHex().c_str());
                pblock->print();

                CheckWork(pblock.get(),
                          *pwalletMain,
                          reservekey,
                          pmemIndexPrev);

                SetThreadPriority(THREAD_PRIORITY_LOWEST);
                break;
            }
            ++pblock->nNonce;

            // Meter hashes/sec
            static int64_t nHashCounter;
            if (nHPSTimerStart == 0)
            {
                nHPSTimerStart = GetTimeMillis();
                nHashCounter = 0;
            }
            else
            {
                nHashCounter += 1;
            }

            if (GetTimeMillis() - nHPSTimerStart > 4000)
            {
                static CCriticalSection cs;
                {
                    LOCK(cs);
                    if (GetTimeMillis() - nHPSTimerStart > 4000)
                    {
                        dHashesPerSec = 1000.0 * nHashCounter /
                                        (GetTimeMillis() - nHPSTimerStart);
                        nHPSTimerStart = GetTimeMillis();
                        nHashCounter = 0;

                        printf("hashmeter %3d CPUs %6.0f khash/s\n",
                               vnThreadsRunning[THREAD_MINER],
                               dHashesPerSec / 1000.0);
                    }
                }
            }

            // Check for stop or if block needs to be rebuilt
            if (fShutdown)
            {
                return;
            }
            if (!fGenerateXST)
            {
                return;
            }
            if (fLimitProcessors &&
                vnThreadsRunning[THREAD_MINER] > nLimitProcessors)
            {
                return;
            }
            if (vNodes.empty())
            {
                break;
            }
            if (++pblock->nNonce >= 0xffff0000)
            {
                break;
            }
            if (nTransactionsUpdated != nTransactionsUpdatedLast &&
                GetTime() - nStart > 60)
            {
                break;
            }
            if (!indexPrev.IsSameAs(pindexBest))
            {
                break;
            }

            int nFork = GetFork(nHeight);

            // Update nTime every few seconds
            if (nFork < XST_FORK006)
            {
                CTxDB txdb("r");
                pblock->nTime = max(indexPrev.GetPastTimeLimit(txdb) + 1,
                                    pblock->GetMaxTransactionTime());
            }

            if (nFork < XST_FORK005)
            {
                pblock->nTime = max(pblock->GetBlockTime(),
                                    (indexPrev.GetBlockTime() -
                                     chainParams.nMaxClockDrift));
            }
            else
            {
                pblock->nTime = max(pblock->GetBlockTime(),
                                    indexPrev.GetBlockTime() + 1);
            }
            pblock->UpdateTime();

            // coinbase timestamp is irrelevant upon XST_FORK006
            if (nFork < XST_FORK005)
            {
                if (pblock->GetBlockTime() >=
                    ((int64_t) pblock->vtx[0].GetTxTime() +
                     chainParams.nMaxClockDrift))
                {
                    break;  // need to update coinbase timestamp
                }
            }
            else if (nFork < XST_FORK006)
            {
                if (pblock->GetBlockTime() >=
                    FutureDrift((int64_t) pblock->vtx[0].GetTxTime()))
                {
                    break;  // need to update coinbase timestamp
                }
            }
        }
#endif /* WITH_MINER */
    }
}

#ifdef WITH_MINER
void static ThreadStealthMiner(void* parg)
{
    CWallet* pwallet = (CWallet*)parg;
    try
    {
        vnThreadsRunning[THREAD_MINER]++;
        StealthMinter(pwallet, PROOFTYPE_POW);
        vnThreadsRunning[THREAD_MINER]--;
    }
    catch (exception& e)
    {
        vnThreadsRunning[THREAD_MINER]--;
        PrintException(&e, "ThreadStealthMiner()");
    }
    catch (...)
    {
        vnThreadsRunning[THREAD_MINER]--;
        PrintException(NULL, "ThreadStealthMiner()");
    }
    nHPSTimerStart = 0;
    if (vnThreadsRunning[THREAD_MINER] == 0)
        dHashesPerSec = 0;
    printf("ThreadStealthMiner exiting, %d threads remaining\n",
           vnThreadsRunning[THREAD_MINER]);
}

void GenerateXST(bool fGenerate, CWallet* pwallet)
{
    fGenerateXST = fGenerate;
    nLimitProcessors = GetArg("-genproclimit", (int64_t) -1);
    if (nLimitProcessors == 0)
        fGenerateXST = false;
    fLimitProcessors = (nLimitProcessors != -1);

    if (fGenerate)
    {
        int nProcessors = boost::thread::hardware_concurrency();
        printf("%d processors\n", nProcessors);
        if (nProcessors < 1)
            nProcessors = 1;
        if (fLimitProcessors && nProcessors > nLimitProcessors)
            nProcessors = nLimitProcessors;
        int nAddThreads = nProcessors - vnThreadsRunning[THREAD_MINER];
        printf("Starting %d StealthMinter threads\n", nAddThreads);
        for (int i = 0; i < nAddThreads; i++)
        {
            if (!NewThread(ThreadStealthMiner, pwallet))
                printf("Error: NewThread(ThreadStealthMiner) failed\n");
            MilliSleep(10);
        }
    }
}
#endif  /* WITH_MINER */
