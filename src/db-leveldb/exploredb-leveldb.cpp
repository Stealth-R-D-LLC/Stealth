// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2020 The Stealth Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file license.txt or http://www.opensource.org/licenses/mit-license.php.

#include <map>

#include <boost/filesystem.hpp>

#include <leveldb/cache.h>
#include <leveldb/filter_policy.h>

#include "exploredb-leveldb.h"
#include "ExploreTx.hpp"
#include "ExploreMovement.hpp"
#include "util.h"

using namespace std;

// the global explore database (see exploredb-leveldb.h)
static leveldb::DB *pexploredbGlobal = NULL;
static leveldb::Options optionsExplore;

static boost::filesystem::path GetExploreDir()
{
    return GetDataDir() / "exploredb";
}

static void FreeExploreOptions()
{
    delete optionsExplore.filter_policy;
    optionsExplore.filter_policy = NULL;
    delete optionsExplore.block_cache;
    optionsExplore.block_cache = NULL;
}

static bool OpenExploreDB()
{
    FreeExploreOptions();
    optionsExplore = leveldb::Options();
    int nCacheSizeMB = GetArg("-dbcache",
                              (int64_t) chainParams.DEFAULT_DBCACHE);
    optionsExplore.block_cache = leveldb::NewLRUCache(nCacheSizeMB * 1048576);
    optionsExplore.filter_policy = leveldb::NewBloomFilterPolicy(10);
    optionsExplore.create_if_missing = true;

    boost::filesystem::path directory = GetExploreDir();
    boost::filesystem::create_directory(directory);
    printf("Opening explore LevelDB in %s\n", directory.string().c_str());
    leveldb::Status status = leveldb::DB::Open(optionsExplore,
                                               directory.string(),
                                               &pexploredbGlobal);
    if (!status.ok())
    {
        pexploredbGlobal = NULL;
        return error("OpenExploreDB(): can't open %s: %s",
                     directory.string().c_str(),
                     status.ToString().c_str());
    }
    return true;
}

bool CExploreDB::Open()
{
    if (pexploredbGlobal)
    {
        return true;
    }
    return OpenExploreDB();
}

bool CExploreDB::IsOpen()
{
    return pexploredbGlobal != NULL;
}

bool CExploreDB::ClearAll()
{
    delete pexploredbGlobal;
    pexploredbGlobal = NULL;
    boost::system::error_code ec;
    boost::filesystem::remove_all(GetExploreDir(), ec);
    if (ec)
    {
        return error("CExploreDB::ClearAll(): can't remove %s: %s",
                     GetExploreDir().string().c_str(), ec.message().c_str());
    }
    printf("Removed the explore database\n");
    return OpenExploreDB();
}

CExploreDB::CExploreDB()
{
    pdb = pexploredbGlobal;
    activeBatch = NULL;
}

bool CExploreDB::TxnBegin()
{
    assert(!activeBatch);
    activeBatch = new leveldb::WriteBatch();
    return true;
}

bool CExploreDB::TxnCommit()
{
    assert(activeBatch);
    if (!pdb)
    {
        TxnAbort();
        return error("CExploreDB::TxnCommit(): explore database not open");
    }
    leveldb::Status status = pdb->Write(leveldb::WriteOptions(), activeBatch);
    delete activeBatch;
    activeBatch = NULL;
    if (!status.ok())
    {
        return error("Explore LevelDB batch commit failure: %s",
                     status.ToString().c_str());
    }
    return true;
}

class CExploreBatchScanner : public leveldb::WriteBatch::Handler {
public:
    std::string needle;
    bool *deleted;
    std::string *foundValue;
    bool foundEntry;

    CExploreBatchScanner() : foundEntry(false) {}

    virtual void Put(const leveldb::Slice& key, const leveldb::Slice& value) {
        if (key.ToString() == needle) {
            foundEntry = true;
            *deleted = false;
            *foundValue = value.ToString();
        }
    }

    virtual void Delete(const leveldb::Slice& key) {
        if (key.ToString() == needle) {
            foundEntry = true;
            *deleted = true;
        }
    }
};

// Reads made during a transaction must see its pending writes.
bool CExploreDB::ScanBatch(const CDataStream &key, string *value,
                           bool *deleted) const
{
    assert(activeBatch);
    *deleted = false;
    CExploreBatchScanner scanner;
    scanner.needle = key.str();
    scanner.deleted = deleted;
    scanner.foundValue = value;
    leveldb::Status status = activeBatch->Iterate(&scanner);
    if (!status.ok())
    {
        throw runtime_error(status.ToString());
    }
    return scanner.foundEntry;
}

/*  Explore index version
 */
bool CExploreDB::ReadExploreVersion(int& nVersionRet)
{
    nVersionRet = 0;
    return Read(EXPLORE_VERSION, nVersionRet);
}
bool CExploreDB::WriteExploreVersion(int nVersion)
{
    return Write(EXPLORE_VERSION, nVersion);
}

/*  Explore best block
 */
bool CExploreDB::ReadExploreBest(uint256& hashRet, int& nHeightRet)
{
    hashRet = 0;
    nHeightRet = -1;
    pair<uint256, int> value;
    if (!Read(EXPLORE_BEST, value))
    {
        return false;
    }
    hashRet = value.first;
    nHeightRet = value.second;
    return true;
}
bool CExploreDB::WriteExploreBest(const uint256& hash, int nHeight)
{
    return Write(EXPLORE_BEST, make_pair(hash, nHeight));
}

/*  Rich list cache
 *  The ADDR_SET_BAL records are contiguous, ordered by balance.
 */
bool CExploreDB::LoadAddressBalances(MapBalanceCounts& mapRet)
{
    if (!pdb)
    {
        return false;
    }
    leveldb::Iterator *iter = pdb->NewIterator(leveldb::ReadOptions());
    CDataStream ssStartKey(SER_DISK, CLIENT_VERSION);
    ssStartKey << make_pair(ADDR_SET_BAL, (int64_t)0);
    iter->Seek(ssStartKey.str());
    int nCountSets = 0;
    bool fOk = true;
    while (iter->Valid())
    {
        if (fRequestShutdown)
        {
            break;
        }
        try
        {
            CDataStream ssKey(SER_DISK, CLIENT_VERSION);
            ssKey.write(iter->key().data(), iter->key().size());
            string strDBLabel;
            ssKey >> strDBLabel;
            if (strDBLabel != EXPLORE_KEY)
            {
                break;
            }
            string strTypeLabel;
            ssKey >> strTypeLabel;
            if (strTypeLabel != ADDR_SET_BAL_LABEL)
            {
                break;
            }
            int64_t nBalance;
            ssKey >> nBalance;
            CDataStream ssValue(SER_DISK, CLIENT_VERSION);
            ssValue.write(iter->value().data(), iter->value().size());
            set<string> setAddr;
            ssValue >> setAddr;
            mapRet[nBalance] = setAddr.size();
        }
        catch (std::exception &e)
        {
            fOk = error("CExploreDB::LoadAddressBalances(): %s", e.what());
            break;
        }
        ++nCountSets;
        if ((nCountSets % 100000) == 0)
        {
            printf("Loaded %d balance address sets\n", nCountSets);
        }
        iter->Next();
    }
    delete iter;
    printf("Loaded %d balance address sets\n", nCountSets);
    return fOk;
}

/*  AddrQty
 *  Parameters - t:type, addr:address, qty:quantity
 */
bool CExploreDB::ReadAddrQty(const exploreKey_t& t, const string& addr, int& qtyRet)
{
    qtyRet = 0;
    ss_key_t key = make_pair(t, addr);
    return ReadRecord(key, qtyRet);
}
bool CExploreDB::WriteAddrQty(const exploreKey_t& t, const string& addr, const int& qty)
{
    return Write(make_pair(t, addr), qty);
}

/*  AddrTx
 *  Parameters - t:type, addr:address, qty:quantity,
                 value:input_info|output_info|inout
 */
bool CExploreDB::RemoveAddrTx(const exploreKey_t& t, const string& addr, const int& qty)
{
    pair<ss_key_t, int> key = make_pair(make_pair(t, addr), qty);
    return RemoveRecord(key);
}
bool CExploreDB::AddrTxIsViable(const exploreKey_t& t, const string& addr, const int& qty)
{
    pair<ss_key_t, int> key = make_pair(make_pair(t, addr), qty);
    return IsViable(key);
}

/*  AddrList
 *  Parameters - t:type, addr:address, qty:quantity, value:inout_list
 */
bool CExploreDB::RemoveAddrList(const exploreKey_t& t, const string& addr, const int& qty)
{
    pair<ss_key_t, int> key = make_pair(make_pair(t, addr), qty);
    return RemoveRecord(key);
}
bool CExploreDB::AddrListIsViable(const exploreKey_t& t, const string& addr, const int& qty)
{
    pair<ss_key_t, int> key = make_pair(make_pair(t, addr), qty);
    return IsViable(key);
}


/*  AddrLookup
 *  Parameters - t:type, addr:address,
 *               txid:TxID, n:vout|vin, qty:quantity
 */
bool CExploreDB::ReadAddrLookup(const exploreKey_t& t, const string& addr,
                           const uint256& txid, const int& n,
                           int& qtyRet)
{
   qtyRet = -1;
   lookup_key_t key = make_pair(make_pair(t, addr), make_pair(txid, n));
   return ReadRecord(key, qtyRet);
}
bool CExploreDB::WriteAddrLookup(const exploreKey_t& t, const string& addr,
                            const uint256& txid, const int& n,
                            const int& qty)
{
   lookup_key_t key = make_pair(make_pair(t, addr), make_pair(txid, n));
   return Write(key, qty);
}
bool CExploreDB::RemoveAddrLookup(const exploreKey_t& t, const string& addr,
                             const uint256& txid, const int& n)
{
   lookup_key_t key = make_pair(make_pair(t, addr), make_pair(txid, n));
   return RemoveRecord(key);
}
bool CExploreDB::AddrLookupIsViable(const exploreKey_t& t, const string& addr,
                               const uint256& txid, const int& n)
{
   lookup_key_t key = make_pair(make_pair(t, addr), make_pair(txid, n));
   return IsViable(key);
}


/*  AddrValue
 *  Parameters - t:type, addr:address, v:value
 */
bool CExploreDB::ReadAddrValue(const exploreKey_t& t, const string& addr,
                          int64_t& vRet)
{
    vRet = 0;
    ss_key_t key = make_pair(t, addr);
    return ReadRecord(key, vRet);
}
bool CExploreDB::WriteAddrValue(const exploreKey_t& t, const string& addr,
                           const int64_t& v)
{
    ss_key_t key = make_pair(t, addr);
    return Write(key, v);
}
bool CExploreDB::AddrValueIsViable(const exploreKey_t& t, const std::string& addr)
{
    ss_key_t key = make_pair(t, addr);
    return IsViable(key);
}

/*  AddrSet
 *  Parameters - t:type, addr:address, b:balance, s:addresses
 */
bool CExploreDB::ReadAddrSet(const exploreKey_t& t, const int64_t b, set<string>& sRet)
{
    sRet.clear();
    pair<exploreKey_t, int64_t> key = make_pair(t, b);
    return ReadRecord(key, sRet);
}
bool CExploreDB::WriteAddrSet(const exploreKey_t& t, const int64_t b, const set<string>& s)
{
    pair<exploreKey_t, int64_t> key = make_pair(t, b);
    return Write(key, s);
}
bool CExploreDB::RemoveAddrSet(const exploreKey_t& t, const int64_t b)
{
    pair<exploreKey_t, int64_t> key = make_pair(t, b);
    return RemoveRecord(key);
}

/*  ExploreTx
 *  Parameters - txid:TxID, extx:ExploreTx
 */
bool CExploreDB::ReadExploreTx(const uint256& txid, ExploreTx& extxRet)
{
   extxRet.SetNull();
   pair<exploreKey_t, uint256> key = make_pair(EXPLORE_TX, txid);
   return ReadRecord(key, extxRet);
}
bool CExploreDB::WriteExploreTx(const uint256& txid, const ExploreTx& extx)
{
   pair<exploreKey_t, uint256> key = make_pair(EXPLORE_TX, txid);
   return Write(key, extx);
}
bool CExploreDB::RemoveExploreTx(const uint256& txid)
{
    pair<exploreKey_t, uint256> key = make_pair(EXPLORE_TX, txid);
    return RemoveRecord(key);
}

/*  Movement index
 *  The counter is a single record; entries are keyed by sequence number.
 */
bool CExploreDB::ReadMovementQty(int& qtyRet)
{
    qtyRet = 0;
    // absent simply means nothing has been indexed yet
    return ReadRecord(MOVEMENT_QTY, qtyRet);
}
bool CExploreDB::WriteMovementQty(const int& qty)
{
    return Write(MOVEMENT_QTY, qty);
}
bool CExploreDB::ReadMovement(const int& n, ExploreMovement& moveRet)
{
    moveRet.SetNull();
    pair<exploreKey_t, int> key = make_pair(MOVEMENT_SEQ, n);
    return Read(key, moveRet);
}
bool CExploreDB::WriteMovement(const int& n, const ExploreMovement& move)
{
    pair<exploreKey_t, int> key = make_pair(MOVEMENT_SEQ, n);
    return Write(key, move);
}
bool CExploreDB::RemoveMovement(const int& n)
{
    pair<exploreKey_t, int> key = make_pair(MOVEMENT_SEQ, n);
    return RemoveRecord(key);
}

