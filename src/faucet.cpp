#include "faucet.h"

#include "base58.h"
#include "init.h"
#include "main.h"
#include "net.h"
#include "wallet.h"

#include <boost/filesystem/fstream.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <algorithm>
#include <array>
#include <ctime>
#include <iomanip>
#include <sstream>
#ifndef WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace Faucet {
namespace {
namespace fs = boost::filesystem;
using boost::property_tree::ptree;
constexpr int64 Day = 86400;
constexpr int64 RequestLifetime = 600;
constexpr size_t MaxPending = 64;
constexpr size_t MaxRecords = 4096;
constexpr int MaxObservationBlocks = 256;
constexpr size_t RequestBytes = 32 + 20 + 8 + 65;

struct Request {
    uint256 id;
    CKeyID key;
    int64 expires = 0;
    std::array<unsigned char, 65> signature{};
};

enum class Phase { Waiting, Attempted, Paid, Another, Expired };
struct Payment {
    uint256 id;
    std::string address;
    std::string ip;
    std::string group;
    int64 accepted = 0;
    int acceptedHeight = 0;
    int due = 0;
    int64 amount = 0;
    Phase phase = Phase::Waiting;
    int64 debit = 0;
    int64 debitTime = 0;
    uint256 transaction;
    int64 retryAt = 0;
};

// Provider fields are accessed under cs_main, except initialization before networking starts.
bool enabled = false;
bool healthy = false;
int64 minimum = 0, maximum = 0, daily = 0, minimumReceived = 0, minimumBalance = 0;
fs::path directory;
std::vector<Payment> payments;

CCriticalSection requestMutex;
Request outgoing;
RequestState outgoingState = RequestState::Failed;
std::string outgoingAddress;
unsigned sent = 0;
unsigned rejected = 0;
int64 requestDeadline = 0;
const CBlockIndex* resultTip = nullptr;
int resultBlocks = 0;

// Callers hold cs_main and requestMutex.
void HoldResult(int blocks)
{
    resultTip = pindexBest;
    resultBlocks = blocks;
}

bool ResultHeld()
{
    if (!resultTip || !pindexBest || nBestHeight < resultTip->nHeight ||
        nBestHeight - resultTip->nHeight >= resultBlocks)
        return false;
    const CBlockIndex* index = pindexBest;
    while (index && index->nHeight > resultTip->nHeight)
        index = index->pprev;
    return index == resultTip;
}

int64 WallTime() { return std::time(nullptr); }

bool Direct(const CNode& peer, CService& actual)
{
    if (!peer.fSuccessfullyConnected || peer.fDisconnect || peer.hSocket == INVALID_SOCKET)
        return false;
    sockaddr_storage socketAddress{};
    socklen_t size = sizeof(socketAddress);
    if (getpeername(peer.hSocket, reinterpret_cast<sockaddr*>(&socketAddress), &size) != 0 ||
        !actual.SetSockAddr(reinterpret_cast<sockaddr*>(&socketAddress)))
        return false;
    return (actual.IsIPv4() || actual.IsIPv6()) && !actual.IsMulticast() &&
           (fTestNet || !actual.IsLocal()) &&
           static_cast<const CService&>(peer.addr) == actual && !IsProxy(actual);
}

std::string IPGroup(const CService& address)
{
    if (address.IsIPv4())
        return address.ToStringIP();
    std::array<unsigned char, 8> prefix{};
    for (unsigned i = 0; i < prefix.size(); ++i)
        prefix[i] = address.GetByte(15 - i);
    return HexStr(prefix.begin(), prefix.end()) + "/64";
}

uint256 RequestHash(const Request& request)
{
    CDataStream bytes(SER_GETHASH, 0);
    bytes << std::string("KumaCoin faucet request v1") << hashGenesisBlock
          << request.id << request.key << request.expires;
    return Hash(bytes.begin(), bytes.end());
}

FILE* OpenFile(const fs::path& path, const char* mode)
{
#ifdef WIN32
    return _wfopen(path.wstring().c_str(), mode[0] == 'w' ? L"wb" : L"ab");
#else
    return fopen(path.c_str(), mode);
#endif
}

bool WriteState()
{
    try
    {
        ptree root, entries;
        root.put("version", 2);
        root.put("network", hashGenesisBlock.GetHex());
        for (const auto& payment : payments)
        {
            ptree entry;
            entry.put("id", payment.id.GetHex());
            entry.put("address", payment.address);
            entry.put("ip", payment.ip);
            entry.put("group", payment.group);
            entry.put("accepted", payment.accepted);
            entry.put("accepted_height", payment.acceptedHeight);
            entry.put("due", payment.due);
            entry.put("amount", payment.amount);
            entry.put("phase", static_cast<int>(payment.phase));
            entry.put("debit", payment.debit);
            entry.put("debit_time", payment.debitTime);
            entry.put("transaction", payment.transaction.GetHex());
            entries.push_back(std::make_pair("", entry));
        }
        root.add_child("payments", entries);
        std::ostringstream buffer;
        boost::property_tree::write_json(buffer, root, true);
        const auto json = buffer.str();
        const auto temporary = directory / "state.json.tmp";
        const auto destination = directory / "state.json";
        FILE* file = OpenFile(temporary, "wb");
        if (!file)
            return false;
        bool written = fwrite(json.data(), 1, json.size(), file) == json.size() && fflush(file) == 0;
#ifdef WIN32
        written = written && _commit(_fileno(file)) == 0;
#else
        written = written && fsync(fileno(file)) == 0;
#endif
        const bool closed = fclose(file) == 0;
        if (!written || !closed)
            return false;
#ifdef WIN32
        return MoveFileExW(temporary.wstring().c_str(), destination.wstring().c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
        if (!RenameOver(temporary, destination))
            return false;
        const int fd = open(directory.c_str(), O_RDONLY);
        if (fd < 0)
            return false;
        const bool synced = fsync(fd) == 0;
        close(fd);
        return synced;
#endif
    }
    catch (const std::exception&)
    {
        return false;
    }
}

bool Save()
{
    if (!WriteState())
    {
        healthy = false;
        printf("faucet: could not persist state; serving suspended\n");
    }
    return healthy;
}

void Log(const Payment& payment, const std::string& amount)
{
    std::ostringstream line;
    line << DateTimeStrFormat("%Y-%m-%dT%H:%M:%SZ", WallTime())
         << ' ' << std::right << std::setw(21) << amount
         << "  " << payment.address << "  " << payment.ip;
    if (payment.transaction != uint256())
        line << "  " << payment.transaction.GetHex();
    line << '\n';
    const auto message = line.str();
    if (FILE* file = OpenFile(directory / "faucet.log", "ab"))
    {
        const bool written = fwrite(message.data(), 1, message.size(), file) == message.size();
        if (fclose(file) != 0 || !written)
            printf("faucet: could not append faucet.log\n");
    }
    else
        printf("faucet: could not open faucet.log\n");
}

void LogPaid(const Payment& payment)
{
    Log(payment, strprintf("%" PRI64d ".%06" PRI64d, payment.amount / COIN, payment.amount % COIN));
}

bool ReadState()
{
    const auto path = directory / "state.json";
    if (!fs::exists(path))
        return !fs::exists(directory / "state.json.tmp") && WriteState();
    if (fs::file_size(path) > 4 * 1024 * 1024)
        return false;
    fs::ifstream file(path);
    ptree root;
    boost::property_tree::read_json(file, root);
    if (root.get<int>("version") != 2 || root.get<std::string>("network") != hashGenesisBlock.GetHex())
        return false;
    for (const auto& node : root.get_child("payments"))
    {
        if (payments.size() >= MaxRecords)
            return false;
        const auto& entry = node.second;
        Payment record;
        record.id.SetHex(entry.get<std::string>("id"));
        record.address = entry.get<std::string>("address");
        record.ip = entry.get<std::string>("ip");
        record.group = entry.get<std::string>("group");
        record.accepted = entry.get<int64>("accepted");
        record.acceptedHeight = entry.get<int>("accepted_height");
        record.due = entry.get<int>("due");
        record.amount = entry.get<int64>("amount");
        const int phase = entry.get<int>("phase");
        record.debit = entry.get<int64>("debit");
        record.debitTime = entry.get<int64>("debit_time");
        record.transaction.SetHex(entry.get<std::string>("transaction"));
        CKeyID key;
        if (record.id == uint256() || !CBitcoinAddress(record.address).GetKeyID(key) ||
            record.group.empty() || record.accepted < 0 || record.accepted > WallTime() + RequestLifetime ||
            record.acceptedHeight < 0 || record.due <= record.acceptedHeight ||
            record.due - record.acceptedHeight > 10 || record.amount <= 0 ||
            !MoneyRange(record.amount) || !MoneyRange(record.debit) || record.debitTime < 0 ||
            phase < 0 || phase > static_cast<int>(Phase::Expired))
            return false;
        record.phase = static_cast<Phase>(phase);
        if ((record.phase == Phase::Attempted || record.phase == Phase::Paid) &&
            (record.debit < record.amount || record.debitTime == 0 || record.transaction == uint256()))
            return false;
        payments.push_back(record);
    }
    return true;
}

bool HasBudget(int64 amount, bool reserve)
{
    int64 available = daily;
    const auto cutoff = WallTime() - Day;
    for (const auto& payment : payments)
    {
        const int64 used = payment.debitTime > cutoff ? payment.debit :
            (reserve && payment.phase == Phase::Waiting ? payment.amount : 0);
        if (used > available)
            return false;
        available -= used;
    }
    return amount <= available;
}

CScript Destination(const Payment& payment)
{
    CScript result;
    result.SetDestination(CBitcoinAddress(payment.address).Get());
    return result;
}

bool Pays(const CTransaction& transaction, const CScript& destination)
{
    if (transaction.IsCoinBase() || transaction.IsCoinStake())
        return false;
    return std::any_of(transaction.vout.begin(), transaction.vout.end(), [&](const CTxOut& output) {
        return output.nValue >= minimumReceived && output.scriptPubKey == destination;
    });
}

void MarkAnother(Payment& payment, const CTransaction& transaction)
{
    payment.transaction = transaction.GetHash();
    payment.phase = Phase::Another;
    if (Save())
        Log(payment, "another");
}

bool Ready()
{
    return enabled && healthy && !fShutdown && !fRequestShutdown && pwalletMain && pindexBest &&
           !IsInitialBlockDownload() && nBestHeight >= GetNumBlocksOfPeers() && GetWarnings("rpc").empty() &&
           !pwalletMain->IsLocked() && !fWalletUnlockMintOnly;
}

bool ReceiveRequest(CNode& peer, CDataStream& body)
{
    CService actual;
    if (!enabled || body.size() != RequestBytes || !Direct(peer, actual))
        return true;

    const auto now = WallTime();
    static int64 verificationSecond = 0;
    static int verifications = 0;
    if (now != verificationSecond)
    {
        verificationSecond = now;
        verifications = 0;
    }
    if (verifications >= 32)
        return true;
    Request request;
    body >> request.id >> request.key >> request.expires;
    body.read(reinterpret_cast<char*>(request.signature.data()), request.signature.size());
    if (request.id == uint256() || request.expires < now || request.expires > now + RequestLifetime)
        return true;
    const std::vector<unsigned char> signature(request.signature.begin(), request.signature.end());
    CKey signingKey;
    ++verifications;
    if (!signingKey.SetCompactSignature(RequestHash(request), signature) ||
        signingKey.GetPubKey().GetID() != request.key)
        return true;

    const auto reject = [&](const char* reason) {
        printf("faucet-wire rejected command=giveme peer=%s request=%s reason=%s\n",
               peer.addr.ToString().c_str(), request.id.GetHex().c_str(), reason);
        peer.faucetAck = request.id;
        peer.faucetAckRejected = true;
        return true;
    };
    if (!Ready())
        return reject("not-ready");
    const auto address = CBitcoinAddress(request.key).ToString();
    const auto group = IPGroup(actual);
    size_t waiting = 0;
    bool alreadyAccepted = false;
    for (const auto& payment : payments)
    {
        waiting += payment.phase == Phase::Waiting;
        if (payment.id == request.id)
        {
            if (payment.address != address || payment.group != group || payment.phase == Phase::Expired)
                return reject("request-conflict");
            alreadyAccepted = true;
        }
        else if (now - payment.accepted < Day && (payment.group == group || payment.address == address))
            return reject("recent-request");
    }
    if (!alreadyAccepted && (waiting >= MaxPending || payments.size() >= MaxRecords ||
                             !HasBudget(minimum, true)))
        return reject("capacity-or-budget");

    if (!alreadyAccepted)
    {
        Payment payment;
        payment.id = request.id;
        payment.address = address;
        payment.ip = actual.ToStringIP();
        payment.group = group;
        payment.accepted = now;
        payment.acceptedHeight = nBestHeight;
        payment.due = nBestHeight + 1 + GetRandInt(10);
        payment.amount = minimum + GetRand(maximum - minimum + 1);
        if (!HasBudget(payment.amount, true))
            return reject("budget");
        payments.push_back(payment);
        if (!Save())
            return reject("state-save");
    }
    // Send the ACK from the normal send loop rather than acquiring a send lock here.
    printf("faucet-wire accepted command=giveme peer=%s request=%s duplicate=%d\n",
           peer.addr.ToString().c_str(), request.id.GetHex().c_str(), alreadyAccepted);
    peer.faucetAck = request.id;
    peer.faucetAckRejected = false;
    return true;
}

void ExpireRequest()
{
    if (outgoingState == RequestState::Pending && GetTimeMillis() >= requestDeadline)
    {
        outgoingState = sent != 0 && rejected == sent ? RequestState::Rejected : RequestState::Failed;
        HoldResult(2);
    }
}
} // namespace

bool Initialize()
{
    if (!GetBoolArg("-faucet", false))
        return false;
    LOCK(cs_main);
    int64_t low = 0, high = 0, limit = 0, observed = 0, reserve = 0;
    if (!ParseMoney(GetArg("-faucetmin", ""), low) || !ParseMoney(GetArg("-faucetmax", ""), high) ||
        !ParseMoney(GetArg("-faucetdaily", ""), limit) ||
        !ParseMoney(GetArg("-faucetminreceived", GetArg("-faucetmin", "")), observed) ||
        !ParseMoney(GetArg("-faucetminbalance", "0"), reserve) ||
        low < MIN_TX_FEE || high < low || limit < high || observed <= 0 ||
        !MoneyRange(limit) || !MoneyRange(observed) || !MoneyRange(reserve))
    {
        printf("faucet: invalid limits; configure faucetmin, faucetmax and faucetdaily\n");
        return false;
    }
    minimum = low;
    maximum = high;
    daily = limit;
    minimumReceived = observed;
    minimumBalance = reserve;
    directory = GetDataDir() / "faucet";
    try
    {
        fs::create_directories(directory);
#ifndef WIN32
        fs::permissions(directory, fs::owner_all);
#endif
        healthy = ReadState();
    }
    catch (const std::exception&)
    {
        healthy = false;
    }
    enabled = healthy;
    if (!enabled)
        printf("faucet: state could not be loaded; serving disabled\n");
    return enabled;
}

bool StartRequest(std::string& error)
{
    LOCK(cs_main);
    {
        LOCK(requestMutex);
        ExpireRequest();
        if (outgoingState == RequestState::Pending)
        {
            error = "A faucet request is already pending";
            return false;
        }
        if (ResultHeld())
        {
            error = "Wait for more blocks after the last faucet result";
            return false;
        }
    }
    const auto fail = [&](const char* message) {
        LOCK(requestMutex);
        outgoingState = RequestState::Failed;
        HoldResult(2);
        error = message;
        return false;
    };
    {
        LOCK(cs_vNodes);
        const bool found = std::any_of(vNodes.begin(), vNodes.end(), [](const CNode* node) {
            CService actual;
            return (node->nServices & NODE_FAUCET) && Direct(*node, actual);
        });
        if (!found)
            return fail("No directly connected faucet peer");
    }
    if (!pwalletMain)
        return fail("Wallet unavailable");
    CCriticalBlock walletLock(pwalletMain->cs_wallet, "pwalletMain->cs_wallet", __FILE__, __LINE__);
    if (pwalletMain->IsLocked() || fWalletUnlockMintOnly)
        return fail("Unlock the wallet to sign a faucet request");

    CKeyID key;
    CKey privateKey;
    bool reused = false;
    for (const auto& entry : pwalletMain->mapAddressBook)
    {
        const CKeyID* candidate = boost::get<CKeyID>(&entry.first);
        if (entry.second == "Faucet" && candidate && pwalletMain->GetKey(*candidate, privateKey))
        {
            key = *candidate;
            reused = true;
            break;
        }
    }
    if (!reused)
    {
        CPubKey publicKey;
        if (!pwalletMain->GetKeyFromPool(publicKey, false) ||
            !pwalletMain->GetKey(publicKey.GetID(), privateKey))
            return fail("Could not allocate a faucet receive address");
        key = publicKey.GetID();
    }
    Request request;
    request.id = GetRandHash();
    request.key = key;
    request.expires = WallTime() + RequestLifetime;
    std::vector<unsigned char> signature;
    if (!privateKey.SignCompact(RequestHash(request), signature) || signature.size() != request.signature.size())
        return fail("Could not sign the faucet request");
    std::copy(signature.begin(), signature.end(), request.signature.begin());
    if (!reused && !pwalletMain->SetAddressBookName(request.key, "Faucet"))
        return fail("Could not save the faucet receive address");
    {
        LOCK(requestMutex);
        resultTip = nullptr;
        outgoing = request;
        outgoingAddress = CBitcoinAddress(request.key).ToString();
        sent = 0;
        rejected = 0;
        outgoingState = RequestState::Pending;
        requestDeadline = GetTimeMillis() + 10000;
    }
    return true;
}

RequestState GetRequestState()
{
    TRY_LOCK(cs_main, chainLock);
    LOCK(requestMutex);
    if (chainLock)
        ExpireRequest();
    return outgoingState;
}

bool IsResultHeld()
{
    TRY_LOCK(cs_main, chainLock);
    if (!chainLock)
        return true;
    LOCK(requestMutex);
    if (ResultHeld())
        return true;
    resultTip = nullptr;
    return false;
}

std::string GetRequestAddress()
{
    LOCK(requestMutex);
    return outgoingAddress;
}

bool HandleMessage(CNode& peer, const std::string& command, CDataStream& body)
{
    printf("faucet-wire receive command=%s peer=%s bytes=%u\n",
           command.c_str(), peer.addr.ToString().c_str(), static_cast<unsigned>(body.size()));
    if (command == "giveme")
        return ReceiveRequest(peer, body);
    if ((command == "givemeack" || command == "givemenack") && body.size() == 32)
    {
        CService actual;
        if (!(peer.nServices & NODE_FAUCET) || !Direct(peer, actual))
            return true;
        uint256 id;
        body >> id;
        LOCK(requestMutex);
        ExpireRequest();
        if (outgoingState == RequestState::Pending && peer.faucetRequestSent == id && outgoing.id == id)
        {
            if (command == "givemeack")
            {
                outgoingState = RequestState::Accepted;
                HoldResult(10);
            }
            else if (!peer.faucetRejectionReceived)
            {
                peer.faucetRejectionReceived = true;
                ++rejected;
            }
            printf("faucet-wire matched command=%s peer=%s request=%s height=%d\n",
                   command.c_str(), peer.addr.ToString().c_str(), id.GetHex().c_str(), nBestHeight);
        }
    }
    return true;
}

void SendToPeer(CNode& peer)
{
    if (peer.faucetAck != uint256())
    {
        const char* command = peer.faucetAckRejected ? "givemenack" : "givemeack";
        peer.PushMessage(command, peer.faucetAck);
        printf("faucet-wire send command=%s peer=%s request=%s\n",
               command, peer.addr.ToString().c_str(), peer.faucetAck.GetHex().c_str());
        peer.faucetAck = uint256();
    }
    LOCK(requestMutex);
    CService actual;
    if (outgoingState == RequestState::Failed || outgoingState == RequestState::Rejected ||
        GetTimeMillis() >= requestDeadline ||
        sent >= 4 || peer.faucetRequestSent == outgoing.id || !(peer.nServices & NODE_FAUCET) ||
        !Direct(peer, actual))
        return;
    peer.PushMessage("giveme", outgoing.id, outgoing.key, outgoing.expires,
                     FLATDATA(outgoing.signature));
    printf("faucet-wire send command=giveme peer=%s request=%s\n",
           peer.addr.ToString().c_str(), outgoing.id.GetHex().c_str());
    peer.faucetRequestSent = outgoing.id;
    peer.faucetRejectionReceived = false;
    ++sent;
}

void ObserveTransaction(const CTransaction& transaction)
{
    if (!enabled || !healthy)
        return;
    for (auto& payment : payments)
        if (payment.phase == Phase::Waiting && Pays(transaction, Destination(payment)))
            MarkAnother(payment, transaction);
}

void ProcessPayments()
{
    if (!enabled)
        return;
    TRY_LOCK(cs_main, chainLock);
    if (!chainLock || !Ready())
        return;
    static int64 nextCheck = 0;
    const auto now = WallTime();
    if (now < nextCheck)
        return;
    nextCheck = now + 5;
    bool changed = false;
    for (auto& payment : payments)
        if (payment.phase == Phase::Waiting && (now - payment.accepted >= Day ||
               nBestHeight - payment.acceptedHeight > MaxObservationBlocks ||
               payment.amount < minimum || payment.amount > maximum))
        {
            payment.phase = Phase::Expired;
            changed = true;
        }
    const auto oldSize = payments.size();
    payments.erase(std::remove_if(payments.begin(), payments.end(), [&](const Payment& payment) {
        return payment.phase != Phase::Waiting && now - payment.accepted > 7 * Day &&
               payment.debitTime <= now - Day;
    }), payments.end());
    if ((changed || oldSize != payments.size()) && !Save())
        return;
    for (auto& payment : payments)
    {
        if (healthy && payment.phase == Phase::Attempted)
        {
            CTransaction transaction;
            uint256 block;
            if (GetTransaction(payment.transaction, transaction, block))
            {
                payment.phase = Phase::Paid;
                if (Save())
                    LogPaid(payment);
            }
        }
        if (!healthy || payment.phase != Phase::Waiting || nBestHeight < payment.due || now < payment.retryAt)
            continue;
        payment.retryAt = now + 60;
        const auto destination = Destination(payment);
        // ObserveTransaction handles new mempool arrivals. An old unconfirmed
        // transaction to a reused address does not by itself cancel a request.
        bool readable = true;
        for (const CBlockIndex* index = pindexBest;
             payment.phase == Phase::Waiting && index && index->nHeight > payment.acceptedHeight;
             index = index->pprev)
        {
            CBlock block;
            if (!block.ReadFromDisk(index))
            {
                readable = false;
                break;
            }
            for (const auto& transaction : block.vtx)
                if (Pays(transaction, destination))
                {
                    MarkAnother(payment, transaction);
                    break;
                }
        }
        if (!healthy || !readable || payment.phase != Phase::Waiting)
            continue;
        LOCK(pwalletMain->cs_wallet);
        if (pwalletMain->IsLocked() || fWalletUnlockMintOnly ||
            !HasBudget(payment.amount, false))
            continue;
        CReserveKey reserve(pwalletMain);
        CWalletTx transaction;
        int64 fee = 0;
        if (!pwalletMain->CreateTransaction(destination, payment.amount, transaction, reserve, fee) ||
            !MoneyRange(fee) || !HasBudget(payment.amount + fee, false))
            continue;
        if (minimumBalance > 0 && pwalletMain->GetBalance() - payment.amount - fee < minimumBalance)
            continue;

        // A crash after this write must never cause a second send for this request.
        payment.phase = Phase::Attempted;
        payment.transaction = transaction.GetHash();
        payment.debit = payment.amount + fee;
        payment.debitTime = WallTime();
        if (!Save())
            return;
        if (fShutdown || fRequestShutdown)
            return;
        if (!pwalletMain->CommitTransaction(transaction, reserve))
        {
            Log(payment, "attempted");
            continue;
        }
        payment.phase = Phase::Paid;
        if (Save())
            LogPaid(payment);
    }
}
} // namespace Faucet
