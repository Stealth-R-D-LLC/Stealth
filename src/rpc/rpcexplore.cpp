// Copyright (c) 2020 Stealth R&D LLC
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "main.h"
#include "bitcoinrpc.h"
#include "txdb-leveldb.h"
#include "exploredb-leveldb.h"
#include "base58.h"

#include "AddrInOutInfo.hpp"
#include "AddrTxInfo.hpp"
#include "ExploreInOutList.hpp"
#include "ExploreInOutLookup.hpp"
#include "ExploreMovement.hpp"
#include "ExploreTx.hpp"
#include "HDTxInfo.hpp"

#include "hdkeys.h"


using namespace json_spirit;
using namespace std;


extern int64_t nMaxDust;
extern MapBalanceCounts mapAddressBalances;

static const unsigned int SEC_PER_DAY = 86400;

//
// Check Explore API
//
string CheckExploreAPI(bool& fHelp)
{
    if (fWithExploreAPI)
    {
       return "== Explore API ==\n";
    }
    else if (fHelp)
    {
       return "== Explore API ==\n";
    }
    else
    {
       fHelp = true;
       return "** ERROR: Explore API only **\n";
    }
}


//
// Types
//
typedef pair<int, int> txkey_t;

class AddrInOutList : public ExploreInOutList
{
public:
    string address;
    AddrInOutList(const string& addressIn,
                  const ExploreInOutList& inoutlistIn)
    : ExploreInOutList(inoutlistIn)
    {
        address = addressIn;
    }
};


//
// Params
//
unsigned int GetMaxHDChildren()
{
    return GetArg("-maxhdchildren", (uint64_t) chainParams.MAX_HD_CHILDREN);
}

unsigned int GetMaxHDInOuts()
{
    return GetArg("-maxhdinouts", (uint64_t) chainParams.MAX_HD_INOUTS);
}

unsigned int GetMaxHDTxs()
{
    return GetArg("-maxhdtxs", (uint64_t) chainParams.MAX_HD_TXS);
}


//
// Inputs/Outputs
//
int GetInOutID(const int nData)
{
    return nData & MASK_ADDR_TX;
}

void GetInputInfo(CTxDB& txdb,
                   const string& strAddress,
                   const int id,
                   vector<AddrTxInfo>& vRet)
{
    ExploreInput input;
    if (!txdb.Explore().ReadAddrTx(ADDR_TX_INPUT, strAddress, id, input))
    {
        throw runtime_error("TSNH: Problem reading input.");
    }
    bool fMakeNew = false;
    if (vRet.empty())
    {
        fMakeNew = true;
    }
    else if (*vRet.back().GetTxID() != input.txid)
    {
        fMakeNew = true;
    }
    if (fMakeNew)
    {
        ExploreTx extx;
        if (!txdb.Explore().ReadExploreTx(input.txid, extx))
        {
            throw runtime_error("TSNH: Problem reading transaction.");
        }
        InOutInfo inout(extx.height, extx.vtx, input);
        AddrTxInfo addrtx;
        addrtx.address = strAddress;
        addrtx.extx = extx;
        addrtx.inouts.insert(inout);
        vRet.push_back(addrtx);
    }
    else
    {
        AddrTxInfo& addrtx = vRet.back();
        InOutInfo inout(addrtx.extx.height, addrtx.extx.vtx, input);
        addrtx.inouts.insert(inout);
    }
}

void GetAddrInputs(CTxDB& txdb,
                   const string& strAddress,
                   const int nStart,
                   const int nMax,
                   const int nQtyInputs,
                   vector<AddrTxInfo>& vRet)
{
    int nStop = min(nStart + nMax - 1, nQtyInputs);
    for (int id = nStart; id <= nStop; ++id)
    {
        GetInputInfo(txdb, strAddress, id, vRet);
    }
}

void GetOutputInfo(CTxDB& txdb,
                   const string& strAddress,
                   const int id,
                   vector<AddrTxInfo>& vRet)
{
    ExploreOutput output;
    if (!txdb.Explore().ReadAddrTx(ADDR_TX_OUTPUT, strAddress, id, output))
    {
        throw runtime_error("TSNH: Problem reading output.");
    }
    if (vRet.empty() || (*vRet.back().GetTxID() != output.txid))
    {
        ExploreTx extx;
        if (!txdb.Explore().ReadExploreTx(output.txid, extx))
        {
            throw runtime_error("TSNH: Problem reading transaction.");
        }
        InOutInfo inout(extx.height, extx.vtx, output);
        AddrTxInfo addrtx;
        addrtx.address = strAddress;
        addrtx.extx = extx;
        addrtx.inouts.insert(inout);
        vRet.push_back(addrtx);
    }
    else
    {
        AddrTxInfo& addrtx = vRet.back();
        InOutInfo inout(addrtx.extx.height, addrtx.extx.vtx, output);
        addrtx.inouts.insert(inout);
    }
}

void GetAddrOutputs(CTxDB& txdb,
                    const string& strAddress,
                    const int nStart,
                    const int nMax,
                    const int nQtyOutputs,
                    vector<AddrTxInfo>& vRet)
{
    int nStop = min(nStart + nMax - 1, nQtyOutputs);
    for (int i = nStart; i <= nStop; ++i)
    {
        GetOutputInfo(txdb, strAddress, i, vRet);
    }
}

// A stake reward (see ADDR_TX_REWARD) stands in for a coinstake or qPoS
// claim in an address's history, so it is listed where the transaction's
// inputs and outputs otherwise would be.
void GetRewardInfo(CTxDB& txdb,
                   const string& strAddress,
                   const int id,
                   vector<AddrTxInfo>& vRet)
{
    ExploreOutput reward;
    if (!txdb.Explore().ReadAddrTx(ADDR_TX_REWARD, strAddress, id, reward))
    {
        throw runtime_error("TSNH: Problem reading stake reward.");
    }
    if (vRet.empty() || (*vRet.back().GetTxID() != reward.txid))
    {
        ExploreTx extx;
        if (!txdb.Explore().ReadExploreTx(reward.txid, extx))
        {
            throw runtime_error("TSNH: Problem reading transaction.");
        }
        InOutInfo inout;
        inout.SetReward(extx.height, extx.vtx, reward);
        AddrTxInfo addrtx;
        addrtx.address = strAddress;
        addrtx.extx = extx;
        addrtx.inouts.insert(inout);
        vRet.push_back(addrtx);
    }
    else
    {
        AddrTxInfo& addrtx = vRet.back();
        InOutInfo inout;
        inout.SetReward(addrtx.extx.height, addrtx.extx.vtx, reward);
        addrtx.inouts.insert(inout);
    }
}

// Reads the record an in-out entry (nData, as stored in a VIO list) refers
// to into inoutinfo, which must already carry the entry's type.
void ReadInOutRecord(CTxDB& txdb,
                     const string& strAddress,
                     const int nData,
                     InOutInfo& inoutinfo)
{
    if (inoutinfo.IsInput())
    {
        if (!txdb.Explore().ReadAddrTx(ADDR_TX_INPUT, strAddress, GetInOutID(nData),
                             inoutinfo.inout.input))
        {
            throw runtime_error("TSNH: Problem reading input.");
        }
    }
    else if (inoutinfo.IsReward())
    {
        if (!txdb.Explore().ReadAddrTx(ADDR_TX_REWARD, strAddress, GetInOutID(nData),
                             inoutinfo.inout.output))
        {
            throw runtime_error("TSNH: Problem reading stake reward.");
        }
    }
    else
    {
        if (!txdb.Explore().ReadAddrTx(ADDR_TX_OUTPUT, strAddress, GetInOutID(nData),
                             inoutinfo.inout.output))
        {
            throw runtime_error("TSNH: Problem reading output.");
        }
    }
}

void GetInOut(CTxDB& txdb,
              const string& strAddress,
              const int id,
              vector<AddrTxInfo>& vAddrTxRet)
{
    ExploreInOutLookup inout;
    if (!txdb.Explore().ReadAddrTx(ADDR_TX_INOUT, strAddress, id, inout))
    {
        throw runtime_error("TSNH: Problem reading inout.");
    }
    if (inout.IsInput())
    {
        GetInputInfo(txdb, strAddress, inout.GetID(), vAddrTxRet);
    }
    else if (inout.IsReward())
    {
        GetRewardInfo(txdb, strAddress, inout.GetID(), vAddrTxRet);
    }
    else
    {
        GetOutputInfo(txdb, strAddress, inout.GetID(), vAddrTxRet);
    }
}

void GetInOuts(CTxDB& txdb,
               const string& strAddress,
               const int nStart,
               const int nMax,
               const int nQtyInOuts,
               vector<AddrTxInfo>& vAddrTxRet)
{
    int nStop = min(nStart + nMax - 1, nQtyInOuts);
    for (int i = nStart; i <= nStop; ++i)
    {
        GetInOut(txdb, strAddress, i, vAddrTxRet);
    }
}


//
// Addresses
//
void GetAddrInfo(const string& strAddress, Object& objRet)
{
    CTxDB txdb;

    if (!txdb.Explore().AddrValueIsViable(ADDR_BALANCE, strAddress))
    {
        throw runtime_error("Address does not exist.");
    }

    int64_t nBalance;
    if (!txdb.Explore().ReadAddrValue(ADDR_BALANCE, strAddress, nBalance))
    {
         throw runtime_error("TSNH: Can't read balance.");
    }

    int nQtyVIO;
    if (!txdb.Explore().ReadAddrQty(ADDR_QTY_VIO, strAddress, nQtyVIO))
    {
         throw runtime_error("TSNH: Can't read number of transactions.");
    }

    int nQtyOutputs;
    if (!txdb.Explore().ReadAddrQty(ADDR_QTY_OUTPUT, strAddress, nQtyOutputs))
    {
         throw runtime_error("TSNH: Can't read number of outputs.");
    }

    int64_t nValueIn;
    if (!txdb.Explore().ReadAddrValue(ADDR_VALUEIN, strAddress, nValueIn))
    {
         throw runtime_error("TSNH: Can't read total value in.");
    }

    int nQtyInputs;
    if (!txdb.Explore().ReadAddrQty(ADDR_QTY_INPUT, strAddress, nQtyInputs))
    {
         throw runtime_error("TSNH: Can't read number of inputs.");
    }

    int64_t nValueOut;
    if (!txdb.Explore().ReadAddrValue(ADDR_VALUEOUT, strAddress, nValueOut))
    {
         throw runtime_error("TSNH: Can't read total value out.");
    }

    int nRank = 0;
    if (nBalance > nMaxDust)
    {
        MapBalanceCounts::const_iterator it;
        for (it = mapAddressBalances.begin(); it != mapAddressBalances.end(); ++it)
        {
            if ((*it).first < nBalance)
            {
                break;
            }
            else if ((*it).first == nBalance)
            {
                // all in a tie have the same rank
                nRank += 1;
                break;
            }
            else
            {
                nRank += (*it).second;
            }
        }
    }

    int nQtyUnspent = nQtyOutputs - nQtyInputs;

    objRet.push_back(Pair("address", strAddress));
    objRet.push_back(Pair("balance", ValueFromAmount(nBalance)));
    objRet.push_back(Pair("rank", (boost::int64_t)nRank));
    objRet.push_back(Pair("transactions", (boost::int64_t)nQtyVIO));
    objRet.push_back(Pair("outputs", (boost::int64_t)nQtyOutputs));
    objRet.push_back(Pair("received", ValueFromAmount(nValueIn)));
    objRet.push_back(Pair("inputs", (boost::int64_t)nQtyInputs));
    objRet.push_back(Pair("sent", ValueFromAmount(nValueOut)));
    objRet.push_back(Pair("unspent", (boost::int64_t)nQtyUnspent));
    objRet.push_back(Pair("in-outs", (boost::int64_t)(nQtyOutputs + nQtyInputs)));
    objRet.push_back(Pair("blocks", (boost::int64_t)nBestHeight));
}

void GetAddrTx(CTxDB& txdb,
               const string& strAddress,
               const int i,
               AddrTxInfo& addrtxRet)
{
    ExploreInOutList vIO;
    if (!txdb.Explore().ReadAddrList(ADDR_LIST_VIO, strAddress, i, vIO))
    {
        throw runtime_error("TSNH: Can't read transaction in-outs");
    }
    // sanity check: ensure the vio has transactions
    if (vIO.vinouts.empty())
    {
        throw runtime_error("TSNH: transaction has no in-outs");
    }
    addrtxRet.inouts.clear();
    BOOST_FOREACH(const int& j, vIO.vinouts)
    {
        InOutInfo inoutinfo(j);
        ReadInOutRecord(txdb, strAddress, j, inoutinfo);
        const uint256* ptxid = inoutinfo.GetTxID();
        if (addrtxRet.extx.IsNull())
        {
            if (!txdb.Explore().ReadExploreTx(*ptxid, addrtxRet.extx))
            {
                throw runtime_error("TSNH: Problem reading transaction.");
            }
        }
        else if (*(addrtxRet.GetTxID()) != *ptxid)
        {
           throw runtime_error("TSNH: In-outs not from the same tx.");
        }
        addrtxRet.address = strAddress;
        inoutinfo.height = addrtxRet.extx.height;
        inoutinfo.vtx = addrtxRet.extx.vtx;
        addrtxRet.inouts.insert(inoutinfo);
    }
}

void GetAddrTxs(CTxDB& txdb,
                const string& strAddress,
                const int nStart,
                const int nMax,
                const int nQtyTxs,
                vector<AddrTxInfo>& vAddrTxRet)
{
    int nStop = min(nStart + nMax - 1, nQtyTxs);
    for (int i = nStart; i <= nStop; ++i)
    {
        AddrTxInfo addrtx;
        GetAddrTx(txdb, strAddress, i, addrtx);
        vAddrTxRet.push_back(addrtx);
    }
}


//
// Stats
//
class StatHelper
{
public:
    string label;
    std::function<int64_t(CBlockIndex*)> Get;
    Value (*Reduce)(const vector<int64_t>&);

    // No CTxDB
    StatHelper(const string& labelIn,
               int64_t (*GetIn)(CBlockIndex*),
               Value (*ReduceIn)(const vector<int64_t>&))
        : label(labelIn), Get(GetIn), Reduce(ReduceIn) {}

    // Using a CTxDB
    StatHelper(const string& labelIn,
               int64_t (*GetIn)(CBlockIndex*, CTxDB*),
               Value (*ReduceIn)(const vector<int64_t>&),
               CTxDB* ptxdb)
        : label(labelIn),
          Get([GetIn, ptxdb](CBlockIndex* p) { return GetIn(p, ptxdb); }),
          Reduce(ReduceIn) {}

    string GetLabel() const { return label; }
};


//
// HD Wallets
//
string GetHDChildAddress(const Bip32::HDKeychain& hdParent,
                         const uint32_t nChild,
                         CPubKey& pubKeyRet)
{
    Bip32::HDKeychain hdChild(hdParent.getChild(nChild));
    uchar_vector_secure vchPub = uchar_vector_secure(hdChild.key());
    pubKeyRet.Set(UCHAR_VECTOR(vchPub));
    CKeyID keyID = pubKeyRet.GetID();
    CBitcoinAddress address;
    address.Set(keyID);
    return address.ToString();
}

void GetHDKeychains(const uchar_vector_secure& vchExtKey,
                    vector<Bip32::HDKeychain>& vRet)
{
    vRet.clear();
    Bip32::HDKeychain hdAccount(vchExtKey);
    Bip32::HDKeychain hdExternal(hdAccount.getChild(0));
    vRet.push_back(hdExternal);
    Bip32::HDKeychain hdChange(hdAccount.getChild(1));
    vRet.push_back(hdChange);
}

bool GetAddrInOuts(CTxDB& txdb,
                   const string& strAddress,
                   vector<HDTxInfo>& vHDTxRet)
{
    if (!txdb.Explore().AddrValueIsViable(ADDR_BALANCE, strAddress))
    {
        return false;
    }

    int nQtyInOuts;
    if (!txdb.Explore().ReadAddrQty(ADDR_QTY_INOUT, strAddress, nQtyInOuts))
    {
         throw runtime_error("TSNH: Can't read number of in-outs.");
    }

    // TODO: build vHDTxRet directly, without vAddrTx
    vector<AddrTxInfo> vAddrTx;
    for (int i = 1; i <= nQtyInOuts; ++i)
    {
        GetInOut(txdb, strAddress, i, vAddrTx);
    }

    BOOST_FOREACH(const AddrTxInfo& addrtx, vAddrTx)
    {
        HDTxInfo hdtx;
        hdtx.extx = addrtx.extx;
        BOOST_FOREACH(const InOutInfo& inout, addrtx.inouts)
        {
           hdtx.addrinouts.insert(AddrInOutInfo(strAddress, inout));
        }
        vHDTxRet.push_back(hdtx);
    }

    return true;
}

void GetHDTxs(const uchar_vector_secure& vchExtKey, vector<HDTxInfo>& vHDTxRet)
{
    const unsigned int nMaxHDChildren = GetMaxHDChildren();
    CTxDB txdb;
    vector<Bip32::HDKeychain> vKeychains;
    GetHDKeychains(vchExtKey, vKeychains);
    vector<HDTxInfo> vHDTxTemp;
    BOOST_FOREACH(const Bip32::HDKeychain& hdParent, vKeychains)
    {
        for (uint32_t nChild = 0; nChild < nMaxHDChildren; ++nChild)
        {
            CPubKey pubKey;
            string strAddress = GetHDChildAddress(hdParent, nChild, pubKey);
            if (!GetAddrInOuts(txdb, strAddress, vHDTxTemp))
            {
                break;
            }
        }
    }
    // results in hdtxes from same txs being contiguous
    sort(vHDTxTemp.begin(), vHDTxTemp.end());
    BOOST_FOREACH(const HDTxInfo& hdtxtemp, vHDTxTemp)
    {
        if (hdtxtemp.GetTxID() == NULL)
        {
           throw runtime_error("TSNH: Txid of temp is null.");
        }
        if (vHDTxRet.empty())
        {
            vHDTxRet.push_back(hdtxtemp);
            continue;
        }
        HDTxInfo& hdtx = vHDTxRet.back();
        if (*hdtxtemp.GetTxID() == *hdtx.GetTxID())
        {
            BOOST_FOREACH(const AddrInOutInfo& addrinout, hdtxtemp.addrinouts)
            {
                hdtx.addrinouts.insert(addrinout);
            }
        }
        else
        {
            vHDTxRet.push_back(hdtxtemp);
        }
    }
}


//////////////////////////////////////////////////////////////////////////////
//
// Addresses

Value getaddressbalance(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size()  != 1))
    {
        throw runtime_error(
            strExploreHelp +
            "getaddressbalance <address>\n"
            "Returns the balance of <address>.");
    }

    string strAddress = params[0].get_str();

    CTxDB txdb;

    if (!txdb.Explore().AddrValueIsViable(ADDR_BALANCE, strAddress))
    {
        throw runtime_error("Address does not exist.");
    }

    int64_t nBalance;
    if (!txdb.Explore().ReadAddrValue(ADDR_BALANCE, strAddress, nBalance))
    {
         throw runtime_error("TSNH: Can't read balance.");
    }

    return FormatMoney(nBalance).c_str();
}

Value getaddressinfo(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size() != 1))
    {
        throw runtime_error(
            strExploreHelp +
            "getaddressinfo <address>\n"
            "Returns info about <address>.");
    }

    string strAddress = params[0].get_str();

    Object obj;
    GetAddrInfo(strAddress, obj);
    return obj;
}


Value getaddressinputs(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size()  < 1) || (params.size() > 3))
    {
        throw runtime_error(
            strExploreHelp +
            "getaddressinputs <address> [start] [max]\n"
            "Returns [max] inputs of <address> beginning with [start]\n"
            "  For example, if [start]=101 and [max]=100 means to\n"
            "  return the second 100 inputs (if possible).\n"
            "    [start] is the nth input (default: 1)\n"
            "    [max] is the max inputs to return (default: 100)");
    }

    string strAddress = params[0].get_str();

    CTxDB txdb;

    int nQtyInputs;
    if (!txdb.Explore().ReadAddrQty(ADDR_QTY_INPUT, strAddress, nQtyInputs))
    {
         throw runtime_error("TSNH: Can't read number of inputs.");
    }

    Array result;

    if (nQtyInputs == 0)
    {
        return result;
    }

    int nStart = 1;
    if (params.size() > 1)
    {
        nStart = params[1].get_int();
        if (nStart < 1)
        {
            throw runtime_error("Start must be greater than 0.");
        }
        if (nStart > nQtyInputs)
        {
            throw runtime_error(
                    strprintf("Start must be less than %d.", nQtyInputs));
        }
    }

    int nMax = 100;
    if (params.size() > 2)
    {
        nMax = params[2].get_int();
        if (nMax < 1)
        {
            throw runtime_error("Max must be greater than 0.");
        }
    }

    int nBestHeightStart = nBestHeight;
    vector<AddrTxInfo> vAddrTx;
    GetAddrInputs(txdb, strAddress, nStart, nMax, nQtyInputs, vAddrTx);
    BOOST_FOREACH(const AddrTxInfo& addrtx, vAddrTx)
    {
        unsigned int i = 0;
        BOOST_FOREACH(const InOutInfo& inout, addrtx.inouts)
        {
            if (inout.IsOutput())
            {
                throw runtime_error("TSNH: In-out is an output.");
            }
            Object objOutput;
            addrtx.AsJSON(nBestHeightStart, i, objOutput);
            result.push_back(objOutput);
            i += 1;
        }
    }

    return result;
}

Value getaddressoutputs(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size()  < 1) || (params.size() > 3))
    {
        throw runtime_error(
            strExploreHelp +
            "getaddressoutputs <address> [start] [max]\n"
            "Returns [max] outputs of <address> beginning with [start]\n"
            "  For example, if [start]=101 and [max]=100 means to\n"
            "  return the second 100 outputs (if possible).\n"
            "    [start] is the nth output (default: 1)\n"
            "    [max] is the max outputs to return (default: 100)");
    }

    string strAddress = params[0].get_str();

    CTxDB txdb;

    int nQtyOutputs;
    if (!txdb.Explore().ReadAddrQty(ADDR_QTY_OUTPUT, strAddress, nQtyOutputs))
    {
         throw runtime_error("TSNH: Can't read number of outputs.");
    }

    Array result;

    if (nQtyOutputs == 0)
    {
        return result;
    }

    int nStart = 1;
    if (params.size() > 1)
    {
        nStart = params[1].get_int();
        if (nStart < 1)
        {
            throw runtime_error("Start must be greater than 0.");
        }
        if (nStart > nQtyOutputs)
        {
            throw runtime_error(
                    strprintf("Start must be less than %d.", nQtyOutputs));
        }
    }

    int nMax = 100;
    if (params.size() > 2)
    {
        nMax = params[2].get_int();
        if (nMax < 1)
        {
            throw runtime_error("Max must be greater than 0.");
        }
    }

    int nBestHeightStart = nBestHeight;
    vector<AddrTxInfo> vAddrTx;
    GetAddrOutputs(txdb, strAddress, nStart, nMax, nQtyOutputs, vAddrTx);
    BOOST_FOREACH(const AddrTxInfo& addrtx, vAddrTx)
    {
        unsigned int i = 0;
        BOOST_FOREACH(const InOutInfo& inout, addrtx.inouts)
        {
            if (inout.IsInput())
            {
                throw runtime_error("TSNH: In-out is an input.");
            }
            Object objOutput;
            addrtx.AsJSON(nBestHeightStart, i, objOutput);
            result.push_back(objOutput);
            i += 1;
        }
    }

    return result;
}

Value getaddresstxspg(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size() < 3) || (params.size() > 4))
    {
        throw runtime_error(
            strExploreHelp +
            "getaddresstxspg <address> <page> <perpage> [ordering]\n"
            "Returns up to <perpage> transactions of <address>\n"
            "  beginning with 1 + (<perpage> * (<page> - 1>))\n"
            "  For example, <page>=2 and <perpage>=20 means to\n"
            "  return transactions 21 - 40 (if possible).\n"
            "    <page> is the page number\n"
            "    <perpage> is the number of transactions per page\n"
            "    [ordering] by blockchain position (default=true -> forward)");
    }

    // leading params = 1 (1st param is <address>, 2nd is <page>)
    static const unsigned int LEADING_PARAMS = 1;

    string strAddress = params[0].get_str();

    CTxDB txdb;

    int nQtyTxs;
    if (!txdb.Explore().ReadAddrQty(ADDR_QTY_VIO, strAddress, nQtyTxs))
    {
         throw runtime_error("TSNH: Can't read number of transactions.");
    }

    if (nQtyTxs == 0)
    {
         throw runtime_error("Address has no transactions.");
    }

    pagination_t pg;
    GetPagination(params, LEADING_PARAMS, nQtyTxs, pg);

    vector<AddrTxInfo> vAddrTx;
    GetAddrTxs(txdb, strAddress, pg.start, pg.max, nQtyTxs, vAddrTx);

    if (!pg.forward)
    {
        reverse(vAddrTx.begin(), vAddrTx.end());
    }

    int nBestHeightStart = nBestHeight;
    Array data;
    BOOST_FOREACH(const AddrTxInfo& addrtx, vAddrTx)
    {
        Object obj;
        addrtx.AsJSON(nBestHeightStart, obj);
        data.push_back(obj);
    }

    Object result;
    result.push_back(Pair("total", nQtyTxs));
    result.push_back(Pair("page", pg.page));
    result.push_back(Pair("per_page", pg.per_page));
    result.push_back(Pair("last_page", pg.last_page));
    result.push_back(Pair("data", data));

    return result;
}

Value getaddressinouts(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size() < 1) || (params.size() > 3))
    {
        throw runtime_error(
            strExploreHelp +
            "getaddressinouts <address> [start] [max]\n"
            "Returns [max] inputs + outputs of <address> beginning with [start]\n"
            "  For example, if [start]=101 and [max]=100 means to\n"
            "  return the second 100 in-outs (if possible).\n"
            "    [start] is the nth in-out (default: 1)\n"
            "    [max] is the max in-outs to return (default: 100)");
    }

    string strAddress = params[0].get_str();

    CTxDB txdb;

    int nQtyInOuts;
    if (!txdb.Explore().ReadAddrQty(ADDR_QTY_INOUT, strAddress, nQtyInOuts))
    {
         throw runtime_error("TSNH: Can't read number of in-outs.");
    }

    Array result;

    if (nQtyInOuts == 0)
    {
        return result;
    }

    int nStart = 1;
    if (params.size() > 1)
    {
        nStart = params[1].get_int();
        if (nStart < 1)
        {
            throw runtime_error("Start must be greater than 0.");
        }
        if (nStart > nQtyInOuts)
        {
            throw runtime_error(
                    strprintf("Start must be less than %d.", nQtyInOuts));
        }
    }

    int nMax = 100;
    if (params.size() > 2)
    {
        nMax = params[2].get_int();
        if (nMax < 1)
        {
            throw runtime_error("Max must be greater than 0.");
        }
    }

    int nBestHeightStart = nBestHeight;
    vector<AddrTxInfo> vAddrTx;
    GetInOuts(txdb, strAddress, nStart, nMax, nQtyInOuts, vAddrTx);

    BOOST_FOREACH(const AddrTxInfo& addrtx, vAddrTx)
    {
        for (unsigned int i = 0; i < addrtx.inouts.size(); ++i)
        {
            Object objInput;
            addrtx.AsJSON(nBestHeightStart, i, objInput);
            result.push_back(objInput);
        }
    }

    return result;
}

Value getaddressinoutspg(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size() < 3) || (params.size() > 4))
    {
        throw runtime_error(
            strExploreHelp +
            "getaddressinoutspg <address> <page> <perpage> [ordering]\n"
            "Returns up to <perpage> inputs + outputs of <address>\n"
            "  beginning with 1 + (<perpage> * (<page> - 1>))\n"
            "  For example, <page>=2 and <perpage>=20 means to\n"
            "  return in-outs 21 - 40 (if possible).\n"
            "    <page> is the page number\n"
            "    <perpage> is the number of input/outputs per page\n"
            "    [ordering] by blockchain position (default=true -> forward)");
    }

    // leading params = 1 (1st param is <address>, 2nd is <page>)
    static const unsigned int LEADING_PARAMS = 1;

    string strAddress = params[0].get_str();

    CTxDB txdb;

    int nQtyInOuts;
    if (!txdb.Explore().ReadAddrQty(ADDR_QTY_INOUT, strAddress, nQtyInOuts))
    {
         throw runtime_error("TSNH: Can't read number of in-outs.");
    }

    if (nQtyInOuts == 0)
    {
         throw runtime_error("Address has no in-outs.");
    }

    pagination_t pg;
    GetPagination(params, LEADING_PARAMS, nQtyInOuts, pg);

    vector<AddrTxInfo> vAddrTx;
    GetInOuts(txdb, strAddress, pg.start, pg.max, nQtyInOuts, vAddrTx);

    int nBestHeightStart = nBestHeight;
    Array data;
    BOOST_FOREACH(const AddrTxInfo& addrtx, vAddrTx)
    {
        for (unsigned int i = 0; i < addrtx.inouts.size(); ++i)
        {
            Object objOutput;
            addrtx.AsJSON(nBestHeightStart, i, objOutput);
            data.push_back(objOutput);
        }
    }

    if (!pg.forward)
    {
        reverse(data.begin(), data.end());
    }

    Object result;
    result.push_back(Pair("total", nQtyInOuts));
    result.push_back(Pair("page", pg.page));
    result.push_back(Pair("per_page", pg.per_page));
    result.push_back(Pair("last_page", pg.last_page));
    result.push_back(Pair("data", data));

    return result;
}


//////////////////////////////////////////////////////////////////////////////
//
// HD Wallets

Value getchildkey(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size() < 2) || (params.size() > 3))
    {
        throw runtime_error(
            strExploreHelp +
            strprintf(
              "getchildkey <extended key> <child> [network byte]\n"
              "Returns key and address information about the child.\n"
              "The [network byte] defaults to %d",
              (int)CBitcoinAddress::PUBKEY_ADDRESS));
    }

    string strExtKey = params[0].get_str();

    uchar_vector_secure vchExtKey;
    if (!DecodeBase58Check(strExtKey, vchExtKey))
    {
        throw runtime_error("Invalid extended key.");
    }

    int nChild = params[1].get_int();

    if ((nChild < 0))
    {
        throw runtime_error("Child number should be positive.");
    }

    int nNetByte = (int)CBitcoinAddress::PUBKEY_ADDRESS;
    if (params.size() > 2)
    {
        nNetByte = params[2].get_int();
        if (nNetByte < 0)
        {
            throw runtime_error("Network byte must be at least 0.");
        }
        if (nNetByte > 255)
        {
            throw runtime_error("Network byte must no greater than 255.");
        }
    }

    Bip32::HDKeychain hdkeychain(vchExtKey);
    hdkeychain = hdkeychain.getChild((uint32_t)nChild);

    uchar_vector_secure vucharExtKey(hdkeychain.extkey());
    string strChildExt(EncodeBase58Check(BYTES(vucharExtKey)));
    uchar_vector_secure vchChildPub = uchar_vector_secure(hdkeychain.key());
    string strChildPub = vchChildPub.getHex();

    CPubKey pubKey(UCHAR_VECTOR(vchChildPub));
    CKeyID keyID = pubKey.GetID();
    CBitcoinAddress address;
    address.Set(keyID, nNetByte);

    Object obj;
    obj.push_back(Pair("extended", strChildExt));
    obj.push_back(Pair("pubkey", strChildPub));
    obj.push_back(Pair("address", address.ToString()));

    return obj;
}


Value gethdaccountpg(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size() < 3) || (params.size() > 4))
    {
        throw runtime_error(
            strExploreHelp +
            "gethdaccountpg <extended key> <page> <perpage> [ordering]\n"
            "Returns up to <perpage> transactions of <extended key>\n"
            "  beginning with 1 + (<perpage> * (<page> - 1>))\n"
            "  For example, <page>=2 and <perpage>=20 means to\n"
            "  return transactions 21 - 40 (if possible).\n"
            "    <page> is the page number\n"
            "    <perpage> is the number of transactions per page\n"
            "    [ordering] by blockchain position (default=true -> forward)");
    }

    // leading params = 1 (1st param is <address>, 2nd is <page>)
    static const unsigned int LEADING_PARAMS = 1;

    const unsigned int nMaxHDChildren = GetMaxHDChildren();
    const unsigned int nMaxHDInOuts = GetMaxHDInOuts();
    const unsigned int nMaxHDTxs = GetMaxHDTxs();

    string strExtKey = params[0].get_str();

    uchar_vector_secure vchExtKey;
    if (!DecodeBase58Check(strExtKey, vchExtKey))
    {
        throw runtime_error("Invalid extended key.");
    }

    vector<Bip32::HDKeychain> vKeychains;
    GetHDKeychains(vchExtKey, vKeychains);

    CTxDB txdb;

    unsigned int nTotalInOuts = 0;
    // natural blockchain ordering
    map<txkey_t, vector<AddrInOutList> > mapHDTx;
    BOOST_FOREACH(const Bip32::HDKeychain& hdParent, vKeychains)
    {
        for (uint32_t n = 0; n < nMaxHDChildren; ++n)
        {
            Bip32::HDKeychain hdChild(hdParent.getChild(n));
            uchar_vector_secure vchPub = uchar_vector_secure(hdChild.key());

            CPubKey pubKey(UCHAR_VECTOR(vchPub));
            CKeyID keyID = pubKey.GetID();
            CBitcoinAddress address;
            address.Set(keyID);
            string strAddress = address.ToString();

            if (!txdb.Explore().AddrValueIsViable(ADDR_BALANCE, strAddress))
            {
                break;
            }

            int nQtyTxs;
            if (!txdb.Explore().ReadAddrQty(ADDR_QTY_VIO, strAddress, nQtyTxs))
            {
                 throw runtime_error("TSNH: Can't read number of vios.");
            }

            if (nQtyTxs == 0)
            {
                throw runtime_error("TSNH: Can't read number of transactions.");
            }

            for (int i = 1; i <= nQtyTxs; ++i)
            {
                ExploreInOutList vIO;
                if (!txdb.Explore().ReadAddrList(ADDR_LIST_VIO, strAddress, i, vIO))
                {
                    throw runtime_error("TSNH: Can't read transaction in-outs");
                }

                // sanity check: ensure the vio has transactions
                if (vIO.vinouts.empty())
                {
                    // this should never happen because
                    //    nQtyTxs says this tx exists
                    throw runtime_error("TSNH: transaction has no in-outs");
                }

                nTotalInOuts += vIO.vinouts.size();

                if (nTotalInOuts > nMaxHDInOuts)
                {
                    throw runtime_error("Too many HD in-outs.");
                }

                AddrInOutList addrinouts(strAddress, vIO);
                txkey_t txkey = make_pair(vIO.height, vIO.vtx);
                mapHDTx[txkey].push_back(AddrInOutList(strAddress, vIO));
                if (mapHDTx.size() > nMaxHDTxs)
                {
                    throw runtime_error("Too many HD transactions.");
                }
            }
        }
    }

    int nTotalTxs = mapHDTx.size();

    pagination_t pg;
    GetPagination(params, LEADING_PARAMS, nTotalTxs, pg);
    int nStop = min(pg.start + pg.max - 1, nTotalTxs);
    int nElements = 1 + nStop - pg.start;
    // sanity checks, TODO can remove later
    if (pg.start < 1)
    {
        throw runtime_error("TSNH: Start of hd tx pagination less than 1.");
    }
    if (pg.start > nTotalTxs)
    {
        throw runtime_error("TSNH: Start of hd tx pagination is too large.");
    }
    if (pg.start > nStop)
    {
        throw runtime_error("TSNH: Stop of hd tx pagination is too small.");
    }
    if (nStop > nTotalTxs)
    {
        throw runtime_error("TSNH: Stop of hd tx pagination is too large.");
    }
    if ((pg.start + nElements - 1) > nTotalTxs)
    {
        throw runtime_error("TSNH: Number of elements is too large.");
    }

    vector<HDTxInfo> vHDTx;

    map<txkey_t, vector<AddrInOutList> >::const_iterator it = mapHDTx.begin();
    advance(it, pg.start - 1);
    map<txkey_t, vector<AddrInOutList> >::const_iterator itStop = it;
    advance(itStop, nElements);
    // outer loop by tx
    for (; it != itStop; ++it)
    {
        vector<AddrInOutList> vinoutlist = it->second;
        HDTxInfo hdtx;
        hdtx.extx.SetNull();
        // middle loop by address
        //    each address has its own in-out list for the tx
        vector<AddrInOutList>::const_iterator jt = vinoutlist.begin();
        for (jt = vinoutlist.begin(); jt != vinoutlist.end(); ++jt)
        {
            if (jt->vinouts.empty())
            {
               throw runtime_error("TSNH: In-out list is empty.");
            }
            // inner loop by in-out (for single address for single tx)
            BOOST_FOREACH(const int& n, jt->vinouts)
            {
                AddrInOutInfo addrinout(n);
                addrinout.address = jt->address;
                ReadInOutRecord(txdb, addrinout.address, n,
                                addrinout.inoutinfo);
                const uint256* ptxid = addrinout.GetTxID();
                if (!ptxid)
                {
                    throw runtime_error("TSNH: In-out ptxid is null.");
                }
                if (hdtx.extx.IsNull())
                {
                    if (!txdb.Explore().ReadExploreTx(*ptxid, hdtx.extx))
                    {
                        throw runtime_error("TSNH: Problem reading transaction.");
                    }
                }
                hdtx.addrinouts.insert(addrinout);
                if (!hdtx.GetTxID())
                {
                    throw runtime_error("TSNH: HD txid is null.");
                }
                if (*hdtx.GetTxID() != *ptxid)
                {
                    throw runtime_error("TSNH: Inouts are from different txs.");
                }
            }  // inner loop (in-out)
        }  // middle loop (address)
        hdtx.SetPayees();
        vHDTx.push_back(hdtx);
    }  // outer loop (tx)

    int nBestHeightStart = nBestHeight;
    Array data;
    BOOST_FOREACH(const HDTxInfo& hdtx, vHDTx)
    {
        Object obj;
        hdtx.AsJSON(nBestHeightStart, obj);
        data.push_back(obj);
    }

    if (!pg.forward)
    {
        reverse(data.begin(), data.end());
    }

    Object result;
    result.push_back(Pair("total", (boost::int64_t)nTotalTxs));
    result.push_back(Pair("page", pg.page));
    result.push_back(Pair("per_page", pg.per_page));
    result.push_back(Pair("last_page", pg.last_page));
    result.push_back(Pair("data", data));

    return result;
}


Value gethdaccount(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size()  != 1))
    {
        throw runtime_error(
            strExploreHelp +
            "gethdaccount <extended key>\n"
            "Returns all transactions for the <extended key>.");
    }

    string strExtKey = params[0].get_str();

    uchar_vector_secure vchExtKey;
    if (!DecodeBase58Check(strExtKey, vchExtKey))
    {
        throw runtime_error("Invalid extended key.");
    }

    vector<HDTxInfo> vHDTx;
    GetHDTxs(vchExtKey, vHDTx);

    int nBestHeightStart = nBestHeight;

    Array result;
    BOOST_FOREACH(const HDTxInfo& hdtx, vHDTx)
    {
        Object item;
        hdtx.AsJSON(nBestHeightStart, item);
        result.push_back(item);
    }

    return result;
}

void DescribeChild(uint64_t i,
                   const tuple<CPubKey, string, int>& t,
                   Object& objRet)
{
    objRet.push_back(Pair("child", i));
    objRet.push_back(Pair("pubkey", HexStr(get<0>(t).Raw())));
    objRet.push_back(Pair("address", get<1>(t)));
    objRet.push_back(Pair("inouts", (int64_t)get<2>(t)));
}

Value gethdaddresses(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size()  != 1))
    {
        throw runtime_error(
            strExploreHelp +
            "gethdaddresses <extended key>\n"
            "Returns all known addresses for the <extended key> "
            "separated by external and change");
    }

    string strExtKey = params[0].get_str();
    uchar_vector_secure vchExtKey;
    if (!DecodeBase58Check(strExtKey, vchExtKey))
    {
        throw runtime_error("Invalid extended key.");
    }

    CTxDB txdb;

    const unsigned int nMaxHDChildren = GetMaxHDChildren();

    Bip32::HDKeychain hdAccount(vchExtKey);

    Bip32::HDKeychain hdExternal(hdAccount.getChild(0));
    vector<tuple<CPubKey, string, int> > vExternalKeys;
    for (uint32_t nChild = 0; nChild < nMaxHDChildren; ++nChild)
    {
        CPubKey pubKey;
        string strAddress = GetHDChildAddress(hdExternal, nChild, pubKey);
        if (!txdb.Explore().AddrValueIsViable(ADDR_BALANCE, strAddress))
        {
            vExternalKeys.push_back(make_tuple(pubKey, strAddress, 0));
            break;
        }
        int nQtyInOuts;
        if (!txdb.Explore().ReadAddrQty(ADDR_QTY_INOUT, strAddress, nQtyInOuts))
        {
            throw runtime_error("TSNH: Can't read number of in-outs.");
        }
        vExternalKeys.push_back(make_tuple(pubKey, strAddress, nQtyInOuts));
    }

    Bip32::HDKeychain hdChange(hdAccount.getChild(1));
    vector<tuple<CPubKey, string, int> > vChangeKeys;
    for (uint32_t nChild = 0; nChild < nMaxHDChildren; ++nChild)
    {
        CPubKey pubKey;
        string strAddress = GetHDChildAddress(hdChange, nChild, pubKey);
        if (!txdb.Explore().AddrValueIsViable(ADDR_BALANCE, strAddress))
        {
            vChangeKeys.push_back(make_tuple(pubKey, strAddress, 0));
            break;
        }
        int nQtyInOuts;
        if (!txdb.Explore().ReadAddrQty(ADDR_QTY_INOUT, strAddress, nQtyInOuts))
        {
            throw runtime_error("TSNH: Can't read number of in-outs.");
        }
        vChangeKeys.push_back(make_tuple(pubKey, strAddress, nQtyInOuts));
    }

    Array aryExternal;
    for (uint64_t i = 0; i < vExternalKeys.size(); ++i)
    {
        Object obj;
        DescribeChild(i, vExternalKeys[i], obj);
        aryExternal.push_back(obj);
    }

    Array aryChange;
    for (uint64_t i = 0; i < vChangeKeys.size(); ++i)
    {
        Object obj;
        DescribeChild(i, vChangeKeys[i], obj);
        aryChange.push_back(obj);
    }

    Object result;
    result.push_back(Pair("external", aryExternal));
    result.push_back(Pair("change", aryChange));

    return result;
}

//////////////////////////////////////////////////////////////////////////////
//
// Richlist

boost::int64_t GetRichListSize(int64_t nMinBalance)
{
    unsigned int nCount = 0;
    MapBalanceCounts::const_iterator it;
    for (it = mapAddressBalances.begin(); it != mapAddressBalances.end(); ++it)
    {
        if ((*it).first < nMinBalance)
        {
            break;
        }
        nCount += (*it).second;
    }
    return static_cast<boost::int64_t>(nCount);
}

Value getmovementspg(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size() < 2) || (params.size() > 4))
    {
        throw runtime_error(
            strExploreHelp +
            strprintf(
            "getmovementspg <page> <perpage> [ordering] [mincoins]\n"
            "Returns up to <perpage> movements.\n"
            "A movement is a transaction paying at least %" PRId64 " XST\n"
            "  (summed by recipient) to an address none of the inputs\n"
            "  came from; a stake returning its own principal is not a\n"
            "  movement.\n"
            "    <page> is the page number\n"
            "    <perpage> is the number of movements per page\n"
            "    [ordering] by blockchain position (default=true -> forward)\n"
            "    [mincoins] additional cutoff for this query, in XST\n"
            "               (0 or absent = the index's own floor)",
            MOVEMENT_FLOOR));
    }

    CTxDB txdb;

    int nQty = 0;
    txdb.Explore().ReadMovementQty(nQty);

    // The index already applies MOVEMENT_FLOOR; this is an ADDITIONAL cutoff
    // for this query only. Each record carries the value that qualified it,
    // so filtering harder needs no rebuild -- but nothing below the floor was
    // ever recorded, so asking for less than that cannot conjure it.
    int64_t nMinCoins = 0;
    if (params.size() > 3)
    {
        nMinCoins = params[3].get_int64();
        if (nMinCoins < 0)
        {
            throw runtime_error("mincoins cannot be negative.");
        }
    }

    // Collected in blockchain order, like every other paged call here:
    // GetPagination() computes its range over a forward sequence and flips it
    // when [ordering] is false. The index is small by construction, so
    // filtering the whole of it per query is cheap, and it is what keeps the
    // cutoff a query-time choice.
    vector<ExploreMovement> vMatched;
    for (int n = 1; n <= nQty; ++n)
    {
        ExploreMovement move;
        if (!txdb.Explore().ReadMovement(n, move))
        {
            continue;
        }
        if (move.nValue < (nMinCoins * COIN))
        {
            continue;
        }
        vMatched.push_back(move);
    }

    int nTotal = (int)vMatched.size();

    Object result;
    result.push_back(Pair("total", (boost::int64_t)nTotal));
    result.push_back(Pair("indexed", (boost::int64_t)nQty));
    result.push_back(Pair("floor", (boost::int64_t)MOVEMENT_FLOOR));
    result.push_back(Pair("mincoins", (boost::int64_t)nMinCoins));

    if (nTotal == 0)
    {
        result.push_back(Pair("page", params[0].get_int()));
        result.push_back(Pair("per_page", params[1].get_int()));
        result.push_back(Pair("last_page", 1));
        result.push_back(Pair("data", Array()));
        return result;
    }

    // leading params = 0 (1st param is <page>)
    static const unsigned int LEADING_PARAMS = 0;
    pagination_t pg;
    GetPagination(params, LEADING_PARAMS, nTotal, pg);

    int nStop = min(pg.start + pg.max - 1, nTotal);
    Array data;
    for (int k = pg.start; k <= nStop; ++k)
    {
        Object obj;
        vMatched[k - 1].AsJSON(obj);
        data.push_back(obj);
    }
    if (!pg.forward)
    {
        reverse(data.begin(), data.end());
    }

    result.push_back(Pair("page", pg.page));
    result.push_back(Pair("per_page", pg.per_page));
    result.push_back(Pair("last_page", pg.last_page));
    result.push_back(Pair("data", data));
    return result;
}


Value getrichlistsize(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size()  > 1))
    {
        throw runtime_error(
            strExploreHelp +
            strprintf(
                "getrichlistsize [minbalance]\n"
                "Returns the number of addresses with balances\n"
                "  greater than [minbalance] (default: %s).",
                FormatMoney(nMaxDust).c_str()));
    }

    int64_t nMinBalance = nMaxDust;
    if (params.size() > 0)
    {
        nMinBalance = AmountFromValue(params[0]);
    }

    return GetRichListSize(nMinBalance);
}



// Fills objRet with the rich list from rank nStart, richest first.
//
// The list is stored as balance -> set of addresses, so ranks do not line up
// with storage: one balance spans as many ranks as there are addresses holding
// it. Either edge of the requested range can fall inside such a set, and the
// two edges want opposite treatment.
//
// The leading surplus is never wanted. The set holding nStart usually begins
// at a better rank, and those addresses are not part of what was asked for --
// returning them shifts every rank in the reply, and in a paged read repeats
// addresses the previous page already delivered. They are skipped here. A
// std::set orders its members consistently, so the same members are skipped
// every time the same rank is asked for, and pages stay stable between calls.
//
// The trailing surplus is the point, when fTies is set. A rich list is a
// leader board: everyone level with the last place asked for shares it, so
// asking for the top 20 when 30 addresses are tied at 20th returns all 49.
// Paged reads clear fTies, because pages have to tile -- there the tie is cut
// at the last rank of the page and the next page resumes inside it.
void GetRichList(int nStart, int nMax, bool fTies, Object& objRet)
{
    CTxDB txdb;
    int nLimit = nStart + nMax - 1;
    // addresses passed so far, so nCount is the rank of the last one seen
    int nCount = 0;

    MapBalanceCounts::const_iterator it;
    for (it = mapAddressBalances.begin(); it != mapAddressBalances.end(); ++it)
    {
        int nSize = static_cast<int>((*it).second);
        if ((nSize + nCount) >= nStart)
        {
            int64_t nBalance = (*it).first;
            set<string> setBalances;
            if (!txdb.Explore().ReadAddrSet(ADDR_SET_BAL, nBalance, setBalances))
            {
                throw runtime_error(
                        strprintf("TSNH: unable to read balance set %s",
                                  FormatMoney(nBalance).c_str()));
            }
            // sanity check
            if (nSize != static_cast<int>(setBalances.size()))
            {
                throw runtime_error(
                        strprintf("TSNH: balance set %s size mismatch",
                                  FormatMoney(nBalance).c_str()));
            }
            // This set holds ranks nCount + 1 through nCount + nSize. Only the
            // first set reached can begin above nStart; for every set after it
            // nSkip comes out non-positive, so nothing is skipped.
            int nSkip = nStart - nCount - 1;
            BOOST_FOREACH(const string& addr, setBalances)
            {
                nCount += 1;
                if (nSkip > 0)
                {
                    nSkip -= 1;
                    continue;
                }
                objRet.push_back(Pair(addr, ValueFromAmount(nBalance)));
                // cut the tie at the last rank asked for
                if (!fTies && (nCount >= nLimit))
                {
                    break;
                }
            }
            // return all that tied for last spot
            if (nCount >= nLimit)
            {
                break;
            }
        }
        else
        {
            nCount += nSize;
        }
    }
}

Value getrichlist(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size()  > 2))
    {
        throw runtime_error(
            strExploreHelp +
            "getrichlist [start] [max]\n"
            "Returns [max] addresses from rich list beginning with [start]\n"
            "  For example, if [start]=101 and [max]=100 means to\n"
            "  return the second 100 richest (if possible).\n"
            "  Addresses tied with the last rank returned are included as well,\n"
            "  the way a leader board shares a place, so more than [max]\n"
            "  addresses can come back. Use getrichlistpg for exact pages.\n"
            "    [start] is the nth richest address (default: 1)\n"
            "    [max] is the max addresses to return (default: 100)");
    }

    Object obj;
    // nothing to count
    if (mapAddressBalances.empty())
    {
        return obj;
    }

    int nStart = 1;
    if (params.size() > 0)
    {
        nStart = params[0].get_int();
        if (nStart < 1)
        {
            throw runtime_error("Start must be greater than 0.");
        }
    }

    int nMax = 100;
    if (params.size() > 1)
    {
        nMax = params[1].get_int();
        if (nMax < 1)
        {
            throw runtime_error("Max must be greater than 0.");
        }
    }

    // leader board semantics: everyone tied for last place is included
    GetRichList(nStart, nMax, true, obj);

    return obj;
}


Value getrichlistpg(const Array &params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || (params.size() < 2) || (params.size() > 3))
    {
        throw runtime_error(
            strExploreHelp +
            "getrichlistpg <page> <perpage> [ordering]\n"
            "Returns up to <perpage> addresses of the rich list\n"
            "  beginning with 1 + (<perpage> * (<page> - 1>))\n"
            "  For example, <page>=2 and <perpage>=20 means to\n"
            "  return addresses ranking 21 - 40 (if possible).\n"
            "  Pages tile exactly: addresses tied across a page boundary are\n"
            "  split between the pages rather than repeated on both.\n"
            "    <page> is the page number\n"
            "    <perpage> is the number of address per page\n"
            "    [ordering] by balance (default=true -> descending)");
    }

    // leading params = 0 (first param is <page>)
    static const unsigned int LEADING_PARAMS = 0;

    if (mapAddressBalances.empty())
    {
         throw runtime_error("No rich list.");
    }

    int64_t nRichListSize = GetRichListSize(nMaxDust);

    pagination_t pg;
    GetPagination(params, LEADING_PARAMS, nRichListSize, pg);

    Object data;
    // exact page: a tie straddling the boundary is cut, and the next page
    // picks it up where this one left off, so pages tile without repeating
    GetRichList(pg.start, pg.max, false, data);

    if (!pg.forward)
    {
        reverse(data.begin(), data.end());
    }

    Object result;
    result.push_back(Pair("total", nRichListSize));
    result.push_back(Pair("page", pg.page));
    result.push_back(Pair("per_page", pg.per_page));
    result.push_back(Pair("last_page", pg.last_page));
    result.push_back(Pair("data", data));

    return result;
}




//////////////////////////////////////////////////////////////////////////////
//
// Blockchain Stats

int64_t IntSum(const vector<int64_t>& vNumbers)
{
    int64_t sum = 0;
    BOOST_FOREACH(const int64_t& value, vNumbers)
    {
        sum += value;
    }
    return sum;
}

Value SumAsAmount(const vector<int64_t>& vNumbers)
{
    return static_cast<boost::int64_t>(IntSum(vNumbers));
}

Value SumAsIntValue(const vector<int64_t>& vNumbers)
{
    return ValueFromAmount(IntSum(vNumbers));
}

double RealMean(const vector<int64_t>& vNumbers)
{
    if (vNumbers.empty())
    {
        return numeric_limits<double>::max();
    }
    int64_t sum = IntSum(vNumbers);
    return static_cast<double>(sum) / static_cast<double>(vNumbers.size());
}

Value MeanAsRealValue(const vector<int64_t>& vNumbers)
{
    return RealMean(vNumbers);
}

int64_t IntMean(const vector<int64_t>& vNumbers)
{
    if (vNumbers.empty())
    {
        return numeric_limits<int64_t>::max();
    }
    int64_t sum = IntSum(vNumbers);
    return sum / static_cast<int64_t>(vNumbers.size());
}


Value MeanAsIntValue(const vector<int64_t>& vNumbers)
{
    return IntMean(vNumbers);
}

double RealRMSD(const vector<int64_t>& vNumbers)
{
    if (vNumbers.empty())
    {
        return numeric_limits<double>::max();
    }
    double mean = RealMean(vNumbers);
    double sumsq = 0.0;
    BOOST_FOREACH(const int64_t& value, vNumbers)
    {
        double d = static_cast<double>(value) - mean;
        sumsq += d * d;
    }
    double variance = sumsq / static_cast<double>(vNumbers.size());
    return sqrt(variance);
}

Value RMSDAsRealValue(const vector<int64_t>& vNumbers)
{
    return RealRMSD(vNumbers);
}

Value GetWindowedValue(const Array& params,
                       const StatHelper& helper)
{
    int nPeriod = params[0].get_int();
    if (nPeriod < 1)
    {
        throw runtime_error(
            "Period should be greater than 0.\n");
    }
    if ((unsigned int) nPeriod > 36525 * SEC_PER_DAY)
    {
        throw runtime_error(
            "Period should be less than 100 years.\n");
    }

    int nWindow = params[1].get_int();
    if (nWindow < 1)
    {
        throw runtime_error(
            "Window size should be greater than 0.\n");
    }
    if (nWindow > nPeriod)
    {
        throw runtime_error(
            "Window size should be less than or equal to period.\n");
    }

    int nGranularity = params[2].get_int();
    if (nGranularity < 1)
    {
        throw runtime_error(
            "Window spacing should be greater than 0.\n");
    }
    if (nGranularity > nWindow)
    {
        throw runtime_error(
            "Window spacing should be less than or equal to window.\n");
    }

    if (pindexBest == NULL)
    {
        throw runtime_error("No blocks.\n");
    }

    CBlockMemIndex *pmemIndex = pmemIndexBest;
    CDiskBlockIndex diskIndex(pindexBest);

    CTxDB txdb("r");

    unsigned int nTime = diskIndex.nTime;
    if (nTime < GetMemIndexTime("GetWindowedValue",
                                pmemIndexGenesisBlock->pnext,
                                &txdb))
    {
        throw runtime_error("TSNH: Invalid block time.\n");
    }

    unsigned int nPeriodEnd = nTime;
    unsigned int nPeriodStart = 1 + nPeriodEnd - nPeriod;

    vector<unsigned int> vBlockTimes;
    vector<int64_t> vNumbers;
    while (pmemIndex->pprev)
    {
        vBlockTimes.push_back(nTime);
        int64_t number = helper.Get(&diskIndex);
        vNumbers.push_back(number);
        pmemIndex = pmemIndex->pprev;
        ReadDiskBlockIndex("GetWindowedValue", pmemIndex, diskIndex, &txdb);
        nTime = diskIndex.nTime;
        if (nTime < nPeriodStart)
        {
            break;
        }
    }

    std::reverse(vBlockTimes.begin(), vBlockTimes.end());
    std::reverse(vNumbers.begin(), vNumbers.end());

    unsigned int nSizePeriod = vBlockTimes.size();

    Array aryWindowStartTimes;
    Array aryTotalBlocks;
    Array aryTotals;

    unsigned int nWindowStart = nPeriodStart;
    unsigned int nWindowEnd = nWindowStart + nWindow - 1;

    unsigned int idx = 0;
    unsigned int idxNext = 0;
    bool fNextUnknown = true;

    while (nWindowEnd < nPeriodEnd)
    {
        if (fNextUnknown)
        {
            idxNext = idx;
        }
        else
        {
            fNextUnknown = true;
        }
        unsigned int nNextWindowStart = nWindowStart + nGranularity;
        unsigned int nWindowBlocks = 0;
        vector<int64_t> vWindowValues;
        for (idx = idxNext; idx < nSizePeriod; ++idx)
        {
            unsigned int nBlockTime = vBlockTimes[idx];
            // assumes blocks are chronologically ordered
            if (nBlockTime > nWindowEnd)
            {
                aryWindowStartTimes.push_back((boost::int64_t)nWindowStart);
                aryTotals.push_back(helper.Reduce(vWindowValues));
                aryTotalBlocks.push_back((boost::int64_t)nWindowBlocks);
                nWindowStart = nNextWindowStart;
                nWindowEnd += nGranularity;
                break;
            }
            nWindowBlocks += 1;
            vWindowValues.push_back(vNumbers[idx]);
            if (fNextUnknown && (nBlockTime >= nNextWindowStart))
            {
                idxNext = idx;
                fNextUnknown = false;
            }
        }
    }

    Object obj;
    obj.push_back(Pair("window_start", aryWindowStartTimes));
    obj.push_back(Pair("number_blocks", aryTotalBlocks));
    obj.push_back(Pair(helper.GetLabel(), aryTotals));

    return obj;
}


static const string strWindowHelp =
            "  last window ends at time of most recent block\n"
            "  - <period> : duration over which to calculate (sec)\n"
            "  - <windowsize> : duration of each window (sec)\n"
            "  - <windowspacing> : duration between start of consecutive windows (sec)\n"
            "Returns an object with attributes:\n"
            "  - window_start: starting time of each window\n"
            "  - number_blocks: number of blocks in each window\n";


int64_t GetTxVolume(CBlockIndex* pindex)
{
    return pindex->nTxVolume;
}

Value gettxvolume(const Array& params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || params.size() < 1 || params.size() > 3)
    {
        throw runtime_error(
            strExploreHelp +
            "gettxvolume <period> <windowsize> <windowspacing>\n" +
            strWindowHelp +
            "  - tx_volume: number of transactions in each window");
    }

    static const string strValueName = "tx_volume";

    StatHelper helper("tx_volume", &GetTxVolume, &SumAsAmount);

    return GetWindowedValue(params, helper);
}


int64_t GetXSTVolume(CBlockIndex* pindex)
{
    return pindex->nXSTVolume;
}

Value getxstvolume(const Array& params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || params.size() < 1 || params.size() > 3)
    {
        throw runtime_error(
            strExploreHelp +
            "getxstvolume <period> <windowsize> <windowspacing>\n" +
            strWindowHelp +
            "  - xst_volume: amount of xst transferred in each window");
    }

    StatHelper helper("xst_volume", &GetXSTVolume, &SumAsIntValue);

    return GetWindowedValue(params, helper);
}

int64_t GetBlockInterval(CBlockIndex* pindex, CTxDB* ptxdb)
{
    if (ptxdb == nullptr)
    {
        throw runtime_error("GetBlockInterval(): TSNH ptxdb is null");
    }
    int64_t interval;
    if (pindex->pnext)
    {
        interval = (int64_t) (GetMemIndexTime("GetBlockInterval",
                                              pindex->pnext,
                                              ptxdb) -
                              pindex->nTime);
    }
    else
    {
        // doubling is an application of the Copernican Principle
        interval = 2 * (GetAdjustedTime() - (int64_t)pindex->nTime);
    }
    return interval;
}

Value getblockinterval(const Array& params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || params.size() < 1 || params.size() > 3)
    {
        throw runtime_error(
            strExploreHelp +
            "getblockinterval <period> <windowsize> <windowspacing>\n" +
            strWindowHelp +
            "  - block_interval: total block interval for the window in seconds");
    }

    CTxDB txdb("r");

    StatHelper helper("block_interval",
                      &GetBlockInterval,
                      &SumAsIntValue,
                      &txdb);

    return GetWindowedValue(params, helper);
}

Value getblockintervalmean(const Array& params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || params.size() < 1 || params.size() > 3)
    {
        throw runtime_error(
            strExploreHelp +
            "getblockintervalmean <period> <windowsize> <windowspacing>\n" +
            strWindowHelp +
            "  - block_interval_mean: rmsd of the block intervals for the "
            "window in seconds");
    }

    CTxDB txdb("r");

    StatHelper helper("block_interval_mean",
                      &GetBlockInterval,
                      &MeanAsRealValue,
                      &txdb);

    return GetWindowedValue(params, helper);
}

Value getblockintervalrmsd(const Array& params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || params.size() < 1 || params.size() > 3)
    {
        throw runtime_error(
            strExploreHelp +
            "getblockintervalrmsd <period> <windowsize> <windowspacing>\n" +
            strWindowHelp +
            "  - block_interval_rmsd: rmsd of the block intervals for the "
            "window in seconds");
    }

    CTxDB txdb("r");

    StatHelper helper("block_interval_rmsd",
                      &GetBlockInterval,
                      &RMSDAsRealValue,
                      &txdb);

    return GetWindowedValue(params, helper);
}

int64_t GetBlockPicoPower(CBlockIndex* pindex)
{
    return static_cast<int64_t>(pindex->nPicoPower);
}

Value getpicopowermean(const Array& params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || params.size() < 1 || params.size() > 3)
    {
        throw runtime_error(
            strExploreHelp +
            "getpicopowermean <period> <windowsize> <windowspacing>\n" +
            strWindowHelp +
            "  - pico_power_mean: mean expressed in units of 1e-12 power");
    }

    StatHelper helper("pico_power_mean", &GetBlockPicoPower, &MeanAsIntValue);

    return GetWindowedValue(params, helper);
}

Value gethourlymissed(const Array& params, bool fHelp)
{
    string strExploreHelp = CheckExploreAPI(fHelp);
    if (fHelp || params.size() != 1)
    {
        throw runtime_error(
            strExploreHelp +
            "gethourlymissed <hours>\n"
            "  - hours: number of hours to look back");
    }

    static const int nStartQPoS = GetQPoSStart();

    // these will likely be user parameters in a future generalized RPC
    // first version is implicit 1 hr / window
    static const int64_t nSecondsPerWindow = 3600;

    static const int64_t nBlocksPerWindow = nSecondsPerWindow /
                                                  QP_TARGET_SPACING;

    if (pindexBest == NULL)
    {
        throw runtime_error("No blocks.\n");
    }

    int nWindows = params[0].get_int();

    if (nWindows < 1)
    {
        throw runtime_error("Number of windows must be greater than 0.");
    }

    CBlockMemIndex* pmemIndex = pmemIndexBest;
    CDiskBlockIndex diskIndex(pindexBest);

    // constrain window boundaries to multiples of QP_TARGET_SPACING
    int64_t nTimeNow = QP_TARGET_SPACING * (diskIndex.nTime / QP_TARGET_SPACING);
    int64_t nTimeBeginning = nTimeNow - (nWindows * nSecondsPerWindow);
    int64_t nTimeLater = nTimeNow;
    int64_t nTimeEarlier = nTimeLater - nSecondsPerWindow;
    int nHeightLater = diskIndex.nHeight;
    int nOvershoot = 0;
    bool fComplete = false;

    CTxDB txdb("r");

    vector<int> vMissed;
    while (nHeightLater > nStartQPoS)
    {
        if (!pmemIndex->pprev)
        {
            // this should never happen: no earlier block
            throw runtime_error("TSNH: No earlier block.");
        }
        pmemIndex = pmemIndex->pprev;
        ReadDiskBlockIndex("gethourlymissed", pmemIndex, diskIndex, &txdb);
        if (diskIndex.nTime <= nTimeEarlier)
        {
            //
            //      + + + o o + + +
            //      <-> <-> <-> <->
            //      1 2 3 4 5 6 7 8
            //        ~
            //
            // Imagine 4 windows, 2 slots per window, we iterate backwards.
            // We start at window 7-8.
            // A complication arises with window 5-6.
            // The window 3-4 ends with a miss (o), so we have to
            // overshoot (backwards), to the previous block (+, slot 3).
            // We calculate the number of slots from 6 to 3, which
            // is 3 (4 - 1 = 3). Windows are 2 slots in width, however,
            // so the overshoot is 3 - 2 = 1.
            // We subtract this overshoot of 1 from the number missed,
            // calculated from the times of blocks at slot 6 and slot 3
            // (amounting to slots 4, 5, and 6).
            // Slot 4 is essentially the overshoot (~).
            // Among slots 4, 5 , and 6, there are 2 misses.
            // However, the overshoot is 1, so subtracting the overshoot
            // from misses yields 2 - 1 = 1 (misses - overshoot = 1).
            // This overshoot carries to the next (earlier) window 3-4,
            // and is added to the number of misses we would calculate,
            // starting at block 3 and looking backwards, stopping
            // at block 2, which is the first hit earlier than window 3-4.
            // In this case, misses = 0 (calculated over just block 3)
            // and undershoot = 1, where undershoot is just the overshoot
            // carried from window 5-6 (block 4 was the overshoot).
            // So, for window 3-4, the total missed is 1:
            //           0 + 1 = 1 (misses + undershoot = 1).

            int nBlocks = nHeightLater - diskIndex.nHeight;

            // See above: nOvershoot is carried and applied as undershoot
            int nMissed = nOvershoot + nBlocksPerWindow - nBlocks;
            int nTimeOvershoot = (nTimeEarlier - diskIndex.nTime);
            // Take modulo nBlocksPerWindow because nTimeOvershoot could span
            // more than 1 window. In these cases, there will be full
            // windows that have no blocks.
            nOvershoot = (nTimeOvershoot / QP_TARGET_SPACING) %
                                                        nBlocksPerWindow;
            nMissed -= nOvershoot;
            vMissed.push_back(nMissed);
            nTimeLater = nTimeEarlier;
            nTimeEarlier = nTimeLater - nSecondsPerWindow;
            // Fills in max missed for every full window without a block.
            for (int i = 0; i < (nTimeOvershoot / nBlocksPerWindow); ++i)
            {
                // Exclude windows with slots beyond the desired interval.
                if (nTimeEarlier < nTimeBeginning)
                {
                    fComplete = true;
                    break;
                }
                vMissed.push_back(nBlocksPerWindow);
                nTimeLater = nTimeEarlier;
                nTimeEarlier = nTimeLater - nSecondsPerWindow;
            }
            if (fComplete)
            {
                break;
            }
            else if (diskIndex.nTime <= nTimeBeginning)
            {
                fComplete = true;
                break;
            }
            nHeightLater = diskIndex.nHeight;
        }
    }

    if (!fComplete)
    {
        throw runtime_error("Not enough blocks for hours.");
    }

    // sanity check
    if ((int)vMissed.size() != nWindows)
    {
        // this should never happen: number of windows mismatch
        throw runtime_error(
                strprintf("TSNH: window mismatch, %d expected, %lu observed",
                          nWindows, vMissed.size()));
    }

    Array result;
    // reverse results to make windows chronological
    for (int i = vMissed.size() - 1; i >= 0; --i)
    {
        result.push_back(vMissed[i]);
    }

    return result;
}
