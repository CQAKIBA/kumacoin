#ifndef KUMACOIN_FAUCET_H
#define KUMACOIN_FAUCET_H

#include <string>

class CDataStream;
class CNode;
class CTransaction;

namespace Faucet {
enum class RequestState { Pending, Accepted, Rejected, Failed };
bool StartRequest(std::string& error);
RequestState GetRequestState();
bool IsResultHeld();
std::string GetRequestAddress();

bool Initialize();
bool HandleMessage(CNode& peer, const std::string& command, CDataStream& body);
void SendToPeer(CNode& peer);
void ObserveTransaction(const CTransaction& transaction);
void ProcessPayments();
}

#endif
