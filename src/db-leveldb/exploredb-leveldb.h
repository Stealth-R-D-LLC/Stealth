// Copyright (c) 2009-2012 The Bitcoin Developers.
// Copyright (c) 2020 The Stealth Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// StealthExplore keeps its address and transaction index in a LevelDB of its
// own, <datadir>/exploredb, separate from the transaction index (txleveldb).
// The explore index is derived entirely from the block chain, so keeping it
// apart means it can be wiped and rebuilt (for an upgrade, for corruption, or
// for -reindexexplore) by removing one directory, without touching the chain
// state.
//
// Like CTxDB, CExploreDB is a cheap wrapper around one global leveldb::DB, so
// instances are made and dropped freely. The global database is opened once,
// in AppInit2() (Step 9), by CExploreDB::Open(). Until then IsOpen() is false
// and block connects and disconnects skip the explore update; Step 9 brings
// the index up to the chain tip, so nothing is lost.
//
// Keys and values are unchanged from when these records lived in the
// txleveldb (all keys start with EXPLORE_KEY).

#ifndef STEALTH_EXPLOREDB_LEVELDB_H
#define STEALTH_EXPLOREDB_LEVELDB_H

#include "main.h"

#include "ExploreConstants.hpp"

#include <map>
#include <set>
#include <string>

#include <leveldb/db.h>
#include <leveldb/write_batch.h>

class ExploreTx;
class ExploreMovement;

///////////////////////////////////////////////////////////////////////////////
// LevelDB Keys
///////////////////////////////////////////////////////////////////////////////
// generalized explore keys
typedef std::pair<exploreKey_t, std::string> ss_key_t;
// amount key (e.g. balances)
typedef std::pair<ss_key_t, int64_t> amount_key_t;
// in-out lookup key
typedef std::pair<uint256, int> txidn_key_t;
typedef std::pair<ss_key_t, txidn_key_t> lookup_key_t;
///////////////////////////////////////////////////////////////////////////////


class CExploreDB
{
public:
    CExploreDB();
    ~CExploreDB()
    {
        // Pending writes belong to this instance only.
        delete activeBatch;
    }

    // Opens the global explore database, creating it if missing. Called once,
    // from AppInit2(). Returns false (and logs why) if it can't be opened.
    static bool Open();
    // True once Open() has succeeded.
    static bool IsOpen();

    // Wipes the explore database: closes it, removes the directory, and
    // reopens it empty. Only for startup, while nothing else is using it.
    static bool ClearAll();

    bool TxnBegin();
    bool TxnCommit();
    bool TxnAbort()
    {
        delete activeBatch;
        activeBatch = NULL;
        return true;
    }
    bool InTxn() const
    {
        return activeBatch != NULL;
    }

    // Explore index version (see EXPLORE_DB_VERSION). False if never written.
    bool ReadExploreVersion(int& nVersionRet);
    bool WriteExploreVersion(int nVersion);

    // The last block whose transactions are in the index. Written with that
    // block's records, so the index and its best block always agree.
    bool ReadExploreBest(uint256& hashRet, int& nHeightRet);
    bool WriteExploreBest(const uint256& hash, int nHeight);

    // Fills the in-memory rich-list cache (balance -> number of addresses)
    // from the ADDR_SET_BAL records.
    bool LoadAddressBalances(MapBalanceCounts& mapRet);

    bool ReadAddrQty(const exploreKey_t& t, const std::string& addr, int& qtyRet);
    bool WriteAddrQty(const exploreKey_t& t, const std::string& addr, const int& qty);

     // Parameters - t:type, addr:address, qty:quantity,
     //              value:input_info|output_info|inout_lookup|inout_list
    template<typename T>
    bool ReadAddrTx(const exploreKey_t& t, const std::string& addr,
                    const int& qty, T& value)
    {
        value.SetNull();
        std::pair<ss_key_t, int> key = std::make_pair(std::make_pair(t, addr), qty);
        return ReadRecord(key, value);
    }
    template<typename T>
    bool WriteAddrTx(const exploreKey_t& t, const std::string& addr,
                     const int& qty, const T& value)
    {
        std::pair<ss_key_t, int> key = std::make_pair(std::make_pair(t, addr), qty);
        return Write(key, value);
    }

    bool RemoveAddrTx(const exploreKey_t& t, const std::string& addr, const int& qty);
    bool AddrTxIsViable(const exploreKey_t& t, const std::string& addr, const int& qty);

    template<typename T>
    bool ReadAddrList(const exploreKey_t& t, const std::string& addr,
                      const int& qty, T& value)
    {
        value.SetNull();
        std::pair<ss_key_t, int> key = std::make_pair(std::make_pair(t, addr), qty);
        return ReadRecord(key, value);
    }
    template<typename T>
    bool WriteAddrList(const exploreKey_t& t, const std::string& addr,
                       const int& qty, const T& value)
    {
        std::pair<ss_key_t, int> key = std::make_pair(std::make_pair(t, addr), qty);
        return Write(key, value);
    }

    bool RemoveAddrList(const exploreKey_t& t, const std::string& addr, const int& qty);
    bool AddrListIsViable(const exploreKey_t& t, const std::string& addr, const int& qty);

    bool ReadAddrLookup(const exploreKey_t& t, const std::string& addr,
                        const uint256& txid, const int& n,
                        int& qtyRet);
    bool WriteAddrLookup(const exploreKey_t& t, const std::string& addr,
                         const uint256& txid, const int& n,
                         const int& qty);
    bool RemoveAddrLookup(const exploreKey_t& t, const std::string& addr,
                          const uint256& txid, const int& n);
    bool AddrLookupIsViable(const exploreKey_t& t, const std::string& addr,
                            const uint256& txid, const int& n);
    bool ReadAddrValue(const exploreKey_t& t, const std::string& addr,
                       int64_t& vRet);
    bool WriteAddrValue(const exploreKey_t& t, const std::string& addr,
                        const int64_t& v);
    bool AddrValueIsViable(const exploreKey_t& t, const std::string& addr);
    bool ReadAddrSet(const exploreKey_t& t, const int64_t b,
                     std::set<std::string>& sRet);
    bool WriteAddrSet(const exploreKey_t& t, const int64_t b, const std::set<std::string>& s);
    bool RemoveAddrSet(const exploreKey_t& t, const int64_t b);

    bool ReadExploreTx(const uint256& txid, ExploreTx& extxRet);
    bool WriteExploreTx(const uint256& txid, const ExploreTx& extx);
    bool RemoveExploreTx(const uint256& txid);

    // Movement index (see ExploreMovement.hpp). A dense sequence 1..qty of
    // transactions that moved value between parties, appended as blocks
    // connect and unwound as they disconnect.
    bool ReadMovementQty(int& qtyRet);
    bool WriteMovementQty(const int& qty);
    bool ReadMovement(const int& n, ExploreMovement& moveRet);
    bool WriteMovement(const int& n, const ExploreMovement& move);
    bool RemoveMovement(const int& n);

private:
    leveldb::DB *pdb;  // Points to the global instance (NULL if not open).

    // A batch stores up writes and deletes for atomic application. When this
    // field is non-NULL, writes/deletes go there instead of directly to disk.
    leveldb::WriteBatch *activeBatch;

    // Returns true and sets (value,false) if activeBatch contains the given key
    // or leaves value alone and sets deleted = true if activeBatch contains a
    // delete for it.
    bool ScanBatch(const CDataStream &key, std::string *value, bool *deleted) const;

    template<typename K, typename T>
    bool Read(const K& key, T& value, bool& fOk)
    {
        fOk = true;
        if (!pdb)
        {
            fOk = false;
            return false;
        }
        CDataStream ssKey(SER_DISK, CLIENT_VERSION);
        ssKey.reserve(1000);
        ssKey << key;
        std::string strValue;

        bool readFromDb = true;
        if (activeBatch) {
            // First we must search for it in the currently pending set of
            // changes to the db. If not found in the batch, go on to read disk.
            bool deleted = false;
            readFromDb = ScanBatch(ssKey, &strValue, &deleted) == false;
            if (deleted) {
                return false;
            }
        }
        if (readFromDb) {
            leveldb::Status status = pdb->Get(leveldb::ReadOptions(),
                                              ssKey.str(), &strValue);
            if (!status.ok())
            {
                if (status.IsNotFound())
                {
                    return false;
                }
                // Some unexpected error.
                printf("Explore LevelDB read failure: %s\n",
                       status.ToString().c_str());
                fOk = false;
                return false;
            }
        }
        // Unserialize value
        try {
            CDataStream ssValue(strValue.data(), strValue.data() + strValue.size(),
                                SER_DISK, CLIENT_VERSION);
            ssValue >> value;
        }
        catch (std::exception &e) {
            fOk = false;
            return false;
        }
        return true;
    }

    template<typename K, typename T>
    bool Read(const K& key, T& value)
    {
        bool fReadOk;
        return Read(key, value, fReadOk);
    }

    template<typename K, typename T>
    bool Write(const K& key, const T& value)
    {
        if (!pdb)
        {
            return false;
        }
        CDataStream ssKey(SER_DISK, CLIENT_VERSION);
        ssKey.reserve(1000);
        ssKey << key;
        CDataStream ssValue(SER_DISK, CLIENT_VERSION);
        ssValue.reserve(10000);
        ssValue << value;

        if (activeBatch) {
            activeBatch->Put(ssKey.str(), ssValue.str());
            return true;
        }
        leveldb::Status status = pdb->Put(leveldb::WriteOptions(),
                                          ssKey.str(), ssValue.str());
        if (!status.ok()) {
            printf("Explore LevelDB write failure: %s\n",
                   status.ToString().c_str());
            return false;
        }
        return true;
    }

    template<typename K>
    bool Erase(const K& key)
    {
        if (!pdb)
        {
            return false;
        }
        CDataStream ssKey(SER_DISK, CLIENT_VERSION);
        ssKey.reserve(1000);
        ssKey << key;
        if (activeBatch)
        {
            activeBatch->Delete(ssKey.str());
            return true;
        }
        leveldb::Status status = pdb->Delete(leveldb::WriteOptions(), ssKey.str());
        return status.ok() || status.IsNotFound();
    }

    // IsViable() returns true only if the record is found somewhere and not
    // marked for deletion in the active batch.
    template<typename K>
    bool IsViable(const K& key)
    {
        if (!pdb)
        {
            return false;
        }
        CDataStream ssKey(SER_DISK, CLIENT_VERSION);
        ssKey.reserve(1000);
        ssKey << key;
        std::string unused;

        if (activeBatch)
        {
            bool deleted;
            if (ScanBatch(ssKey, &unused, &deleted))
            {
                return !deleted;
            }
        }

        leveldb::Status status = pdb->Get(leveldb::ReadOptions(),
                                          ssKey.str(), &unused);
        return status.IsNotFound() == false;
    }

    // Unlike Read(), true when the record is merely absent; false only when
    // a record exists but can't be read.
    template<typename K, typename T>
    bool ReadRecord(const K& key, T& value)
    {
        bool fReadOk;
        Read(key, value, fReadOk);
        return fReadOk;
    }

    template<typename K>
    bool RemoveRecord(const K& key)
    {
        if (IsViable(key))
        {
            return Erase(key);
        }
        return false;
    }
};

#endif // STEALTH_EXPLOREDB_LEVELDB_H
