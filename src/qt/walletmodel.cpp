#include "walletmodel.h"
#include "guiconstants.h"
#include "optionsmodel.h"
#include "addresstablemodel.h"
#include "transactiontablemodel.h"

#include "ui_interface.h"
#include "wallet.h"
#include "walletdb.h" // for BackupWallet
#include "base58.h"

#include <boost/bind/bind.hpp>
#include <QSet>
#include <QTimer>
#include <QThread>
#include <algorithm>
#include <memory>
#include <atomic>

class WalletModel::BalanceWorker : public QThread
{
public:
    enum Status { Idle, Pending, Complete, Failed };
    struct Job
    {
        explicit Job(CWallet *wallet) : wallet(wallet), status(Idle), stopped(false), progress(0) {}
        CWallet *wallet;
        std::atomic<Status> status;
        std::atomic<bool> stopped;
        std::atomic<int> progress;
        uint256 cursor;
        const CBlockIndex *tip;
        qint64 balance, stake, unconfirmed, immature, utxoCount;
        int64 started, workMs, chainWaitMs, nextProgress;
        uint64 scanned, total, slices, walletBusy, restarts;

        void reset()
        {
            tip = NULL;
            scanned = total = 0;
            progress.store(0);
            balance = stake = unconfirmed = immature = utxoCount = 0;
        }

        void service() try
        {
            if(status.load() != Pending)
                return;
            if(stopped.load())
                return;
            bool complete = false;
            {
                const int64 waitingSince = GetTimeMillis();
                LOCK(cs_main);
                chainWaitMs += GetTimeMillis() - waitingSince;
                if(stopped.load())
                    return;
                {
                    TRY_LOCK(wallet->cs_wallet, walletLock);
                    if(!walletLock)
                        ++walletBusy;
                    else
                    {
                        const int64 began = GetTimeMillis();
                        if(tip && !tip->IsInMainChain())
                        {
                            reset();
                            ++restarts;
                        }
                        tip = pindexBest;
                        if(!scanned)
                            total = wallet->mapWallet.size();
                        ++slices;
                        std::map<uint256, CWalletTx>::const_iterator it =
                            scanned ? wallet->mapWallet.upper_bound(cursor) : wallet->mapWallet.begin();
                        for(unsigned int count = 0; count < 4096 && it != wallet->mapWallet.end(); ++count)
                        {
                            cursor = it->first;
                            ++scanned;
                            const CWalletTx &tx = it->second;
                            unsigned int availableOutputs = 0;
                            const int64 credit = tx.GetAvailableCredit(true, &availableOutputs);
                            if(credit)
                            {
                                if(tx.IsConfirmed())
                                {
                                    balance += credit;
                                    if(tx.IsInMainChain())
                                        utxoCount += availableOutputs;
                                }
                                else
                                    unconfirmed += credit;
                            }
                            if(tx.IsCoinStake() && tx.GetBlocksToMaturity() > 0 && tx.GetDepthInMainChain() > 0)
                                stake += wallet->GetCredit(tx);
                            if(tx.IsCoinBase() && tx.GetBlocksToMaturity() > 0 && tx.IsInMainChain())
                                immature += wallet->GetCredit(tx);
                            ++it;
                            if((count + 1) % 16 == 0 && GetTimeMillis() - began >= 5)
                                break;
                        }
                        complete = it == wallet->mapWallet.end();
                        if(total)
                            progress.store(complete ? 1000 : std::min(999, (int)(1000 * scanned / total)));
                        workMs += GetTimeMillis() - began;
                    }
                }
            }
            const int64 now = GetTimeMillis();
            if(complete || now >= nextProgress)
            {
                const int64 elapsed = now - started;
                if (fLogPerformance)
                    OutputDebugStringF("wallet-ui-balance-worker stage=%s mode=blocking-worker scanned=%"PRIu64" elapsed_ms=%"PRId64" work_ms=%"PRId64" wait_ms=%"PRId64" chain_wait_ms=%"PRId64" slices=%"PRIu64" wallet_busy=%"PRIu64" restarts=%"PRIu64"\n",
                                      complete ? "complete" : "progress", scanned, elapsed, workMs,
                                      elapsed - workMs, chainWaitMs, slices, walletBusy, restarts);
                nextProgress = now + 10000;
            }
            if(complete)
                status.store(Complete);
        }
        catch(std::exception &e)
        {
            PrintExceptionContinue(&e, "Wallet balance calculation");
            status.store(Failed);
        }
    };

    explicit BalanceWorker(CWallet *wallet) : job(new Job(wallet)) {}

    ~BalanceWorker()
    {
        job->stopped.store(true);
        wait();
    }

    void start()
    {
        job->reset();
        job->started = GetTimeMillis();
        job->workMs = 0;
        job->chainWaitMs = 0;
        job->nextProgress = job->started + 10000;
        job->slices = job->walletBusy = job->restarts = 0;
        if (fLogPerformance)
            OutputDebugStringF("wallet-ui-balance-worker stage=start mode=blocking-worker\n");
        job->status.store(Pending);
        QThread::start();
    }

    std::unique_ptr<Job> job;
protected:
    void run()
    {
        while(!job->stopped.load() && job->status.load() == Pending)
        {
            job->service();
            if(job->status.load() == Pending)
                msleep(5);
        }
    }
};

using namespace boost::placeholders;

WalletModel::WalletModel(CWallet *wallet, OptionsModel *optionsModel, QObject *parent) :
    QObject(parent), wallet(wallet), optionsModel(optionsModel), addressTableModel(0),
    transactionTableModel(0),
    cachedBalance(0), cachedStake(0), cachedUnconfirmedBalance(0), cachedImmatureBalance(0),
    cachedUtxoCount(0),
    cachedNumTransactions(0),
    cachedEncryptionStatus(Unencrypted),
    cachedNumBlocks(0), balanceWorker(new BalanceWorker(wallet)),
    balancePending(true), balanceRunning(false), nextBalanceUpdate(0),
    balanceAvailable(false), lastBalanceProgress(0)
{
    addressTableModel = new AddressTableModel(wallet, this);
    transactionTableModel = new TransactionTableModel(wallet, this);

    // This timer will be fired repeatedly to update the balance
    pollTimer = new QTimer(this);
    connect(pollTimer, SIGNAL(timeout()), this, SLOT(pollBalanceChanged()));
    pollTimer->start(MODEL_UPDATE_DELAY);

    subscribeToCoreSignals();
}

WalletModel::~WalletModel()
{
    unsubscribeFromCoreSignals();
    delete balanceWorker;
}

qint64 WalletModel::getBalance() const
{
    return cachedBalance;
}

qint64 WalletModel::getUnconfirmedBalance() const
{
    return cachedUnconfirmedBalance;
}

qint64 WalletModel::getStake() const
{
    return cachedStake;
}

qint64 WalletModel::getImmatureBalance() const
{
    return cachedImmatureBalance;
}

int WalletModel::getNumTransactions() const
{
    TRY_LOCK(wallet->cs_wallet, walletLock);
    return walletLock ? (int)wallet->mapWallet.size() : (int)cachedNumTransactions;
}

void WalletModel::updateStatus()
{
    EncryptionStatus newEncryptionStatus = getEncryptionStatus();

    if(cachedEncryptionStatus != newEncryptionStatus)
        emit encryptionStatusChanged(newEncryptionStatus);
}

void WalletModel::pollBalanceChanged()
{
    if(balanceRunning)
    {
        const BalanceWorker::Status result = balanceWorker->job->status.load();
        if(result == BalanceWorker::Complete)
            balanceCalculationFinished();
        else if(result == BalanceWorker::Failed)
        {
            balanceRunning = false;
            balancePending = true;
            nextBalanceUpdate = GetTimeMillis() + 30000;
            emit balanceCalculationStateChanged(tr("計算待ち"));
        }
        else
        {
            const int progress = balanceWorker->job->progress.load();
            if(progress != lastBalanceProgress)
            {
                lastBalanceProgress = progress;
                emit balanceCalculationStateChanged(tr("計算中 %1%").arg(progress / 10.0, 0, 'f', 1));
            }
        }
    }

    const int numTransactions = getNumTransactions();
    if(cachedNumTransactions != numTransactions)
    {
        cachedNumTransactions = numTransactions;
        emit numTransactionsChanged(numTransactions);
    }

    if(nBestHeight != cachedNumBlocks)
    {
        // Balance and number of transactions might have changed
        cachedNumBlocks = nBestHeight;
        requestBalanceUpdate();
    }
    const int64 now = GetTimeMillis();
    if(balancePending && !balanceRunning && now >= nextBalanceUpdate)
    {
        // The first calculation starts immediately. During catch-up, leave
        // five minutes between a completed calculation and the next one.
        if(nextBalanceUpdate && now < nextBalanceUpdate + 270000)
        {
            TRY_LOCK(cs_main, chainLock);
            if(!chainLock || IsInitialBlockDownload() || nBestHeight < GetNumBlocksOfPeers())
                return;
        }
        balancePending = false;
        balanceRunning = true;
        lastBalanceProgress = 0;
        emit balanceCalculationStateChanged(tr("計算中 0.0%"));
        balanceWorker->start();
    }
}

void WalletModel::requestBalanceUpdate()
{
    if(!balancePending)
    {
        balancePending = true;
        if(!balanceRunning)
            emit balanceCalculationStateChanged(tr("計算待ち"));
    }
}

void WalletModel::balanceCalculationFinished()
{
    balanceRunning = false;
    nextBalanceUpdate = GetTimeMillis() + 30000;
    cachedBalance = balanceWorker->job->balance;
    cachedStake = balanceWorker->job->stake;
    cachedUnconfirmedBalance = balanceWorker->job->unconfirmed;
    cachedImmatureBalance = balanceWorker->job->immature;
    cachedUtxoCount = balanceWorker->job->utxoCount;
    balanceAvailable = true;
    emit balanceChanged(cachedBalance, cachedStake, cachedUnconfirmedBalance, cachedImmatureBalance);
    emit balanceCalculationStateChanged(balancePending ? tr("計算待ち") : QString());
}

void WalletModel::updateTransaction(const QString &hash, int status)
{
    if(transactionTableModel)
        transactionTableModel->updateTransaction(hash, status);

    // Balance might have changed. The timer refreshes the transaction counter.
    requestBalanceUpdate();
}

void WalletModel::updateAddressBook(const QString &address, const QString &label, bool isMine, int status)
{
    if(addressTableModel)
        addressTableModel->updateEntry(address, label, isMine, status);
}

bool WalletModel::validateAddress(const QString &address)
{
    CBitcoinAddress addressParsed(address.toStdString());
    return addressParsed.IsValid();
}

WalletModel::SendCoinsReturn WalletModel::sendCoins(const QList<SendCoinsRecipient> &recipients)
{
    qint64 total = 0;
    QSet<QString> setAddress;
    QString hex;

    if(recipients.empty())
    {
        return OK;
    }

    // Pre-check input data for validity
    foreach(const SendCoinsRecipient &rcp, recipients)
    {
        if(!validateAddress(rcp.address))
        {
            return InvalidAddress;
        }
        setAddress.insert(rcp.address);

        if(rcp.amount <= 0)
        {
            return InvalidAmount;
        }
        total += rcp.amount;
    }

    if(recipients.size() > setAddress.size())
    {
        return DuplicateAddress;
    }

    if(total > wallet->GetBalance())
    {
        return AmountExceedsBalance;
    }

    if((total + nTransactionFee) > wallet->GetBalance())
    {
        return SendCoinsReturn(AmountWithFeeExceedsBalance, nTransactionFee);
    }

    {
        LOCK2(cs_main, wallet->cs_wallet);

        // Sendmany
        std::vector<std::pair<CScript, int64> > vecSend;
        foreach(const SendCoinsRecipient &rcp, recipients)
        {
            CScript scriptPubKey;
            scriptPubKey.SetDestination(CBitcoinAddress(rcp.address.toStdString()).Get());
            vecSend.push_back(make_pair(scriptPubKey, rcp.amount));
        }

        CWalletTx wtx;
        CReserveKey keyChange(wallet);
        int64 nFeeRequired = 0;
        bool fCreated = wallet->CreateTransaction(vecSend, wtx, keyChange, nFeeRequired);

        if(!fCreated)
        {
            if((total + nFeeRequired) > wallet->GetBalance())
            {
                return SendCoinsReturn(AmountWithFeeExceedsBalance, nFeeRequired);
            }
            return TransactionCreationFailed;
        }
        if(!uiInterface.ThreadSafeAskFee(nFeeRequired, tr("Sending...").toStdString()))
        {
            return Aborted;
        }
        if(!wallet->CommitTransaction(wtx, keyChange))
        {
            return TransactionCommitFailed;
        }
        hex = QString::fromStdString(wtx.GetHash().GetHex());
    }

    // Add addresses / update labels that we've sent to to the address book
    foreach(const SendCoinsRecipient &rcp, recipients)
    {
        std::string strAddress = rcp.address.toStdString();
        CTxDestination dest = CBitcoinAddress(strAddress).Get();
        std::string strLabel = rcp.label.toStdString();
        {
            LOCK(wallet->cs_wallet);

            std::map<CTxDestination, std::string>::iterator mi = wallet->mapAddressBook.find(dest);

            // Check if we have a new address or an updated label
            if (mi == wallet->mapAddressBook.end() || mi->second != strLabel)
            {
                wallet->SetAddressBookName(dest, strLabel);
            }
        }
    }

    return SendCoinsReturn(OK, 0, hex);
}

OptionsModel *WalletModel::getOptionsModel()
{
    return optionsModel;
}

AddressTableModel *WalletModel::getAddressTableModel()
{
    return addressTableModel;
}

TransactionTableModel *WalletModel::getTransactionTableModel()
{
    return transactionTableModel;
}

WalletModel::EncryptionStatus WalletModel::getEncryptionStatus() const
{
    if(!wallet->IsCrypted())
    {
        return Unencrypted;
    }
    else if(wallet->IsLocked())
    {
        return Locked;
    }
    else
    {
        return Unlocked;
    }
}

bool WalletModel::setWalletEncrypted(bool encrypted, const SecureString &passphrase)
{
    if(encrypted)
    {
        // Encrypt
        return wallet->EncryptWallet(passphrase);
    }
    else
    {
        // Decrypt -- TODO; not supported yet
        return false;
    }
}

bool WalletModel::setWalletLocked(bool locked, const SecureString &passPhrase)
{
    if(locked)
    {
        // Lock
        return wallet->Lock();
    }
    else
    {
        // Unlock
        return wallet->Unlock(passPhrase);
    }
}

bool WalletModel::changePassphrase(const SecureString &oldPass, const SecureString &newPass)
{
    bool retval;
    {
        LOCK(wallet->cs_wallet);
        wallet->Lock(); // Make sure wallet is locked before attempting pass change
        retval = wallet->ChangeWalletPassphrase(oldPass, newPass);
    }
    return retval;
}

bool WalletModel::backupWallet(const QString &filename)
{
    return BackupWallet(*wallet, filename.toLocal8Bit().data());
}

// Handlers for core signals
static void NotifyKeyStoreStatusChanged(WalletModel *walletmodel, CCryptoKeyStore *wallet)
{
    OutputDebugStringF("NotifyKeyStoreStatusChanged\n");
    QMetaObject::invokeMethod(walletmodel, "updateStatus", Qt::QueuedConnection);
}

static void NotifyAddressBookChanged(WalletModel *walletmodel, CWallet *wallet, const CTxDestination &address, const std::string &label, bool isMine, ChangeType status)
{
    OutputDebugStringF("NotifyAddressBookChanged %s %s isMine=%i status=%i\n", CBitcoinAddress(address).ToString().c_str(), label.c_str(), isMine, status);
    QMetaObject::invokeMethod(walletmodel, "updateAddressBook", Qt::QueuedConnection,
                              Q_ARG(QString, QString::fromStdString(CBitcoinAddress(address).ToString())),
                              Q_ARG(QString, QString::fromStdString(label)),
                              Q_ARG(bool, isMine),
                              Q_ARG(int, status));
}

static void NotifyTransactionChanged(WalletModel *walletmodel, CWallet *wallet, const uint256 &hash, ChangeType status)
{
    if (fLogPerformance)
        OutputDebugStringF("NotifyTransactionChanged %s status=%i\n", hash.GetHex().c_str(), status);
    QMetaObject::invokeMethod(walletmodel, "updateTransaction", Qt::QueuedConnection,
                              Q_ARG(QString, QString::fromStdString(hash.GetHex())),
                              Q_ARG(int, status));
}

void WalletModel::subscribeToCoreSignals()
{
    // Connect signals to wallet
    wallet->NotifyStatusChanged.connect(boost::bind(&NotifyKeyStoreStatusChanged, this, _1));
    wallet->NotifyAddressBookChanged.connect(boost::bind(NotifyAddressBookChanged, this, _1, _2, _3, _4, _5));
    wallet->NotifyTransactionChanged.connect(boost::bind(NotifyTransactionChanged, this, _1, _2, _3));
}

void WalletModel::unsubscribeFromCoreSignals()
{
    // Disconnect signals from wallet
    wallet->NotifyStatusChanged.disconnect(boost::bind(&NotifyKeyStoreStatusChanged, this, _1));
    wallet->NotifyAddressBookChanged.disconnect(boost::bind(NotifyAddressBookChanged, this, _1, _2, _3, _4, _5));
    wallet->NotifyTransactionChanged.disconnect(boost::bind(NotifyTransactionChanged, this, _1, _2, _3));
}

// WalletModel::UnlockContext implementation
WalletModel::UnlockContext WalletModel::requestUnlock()
{
    bool was_locked = getEncryptionStatus() == Locked;
    if(was_locked)
    {
        // Request UI to unlock wallet
        emit requireUnlock();
    }
    // If wallet is still locked, unlock was failed or cancelled, mark context as invalid
    bool valid = getEncryptionStatus() != Locked;

    return UnlockContext(this, valid, was_locked);
}

WalletModel::UnlockContext::UnlockContext(WalletModel *wallet, bool valid, bool relock):
        wallet(wallet),
        valid(valid),
        relock(relock)
{
}

WalletModel::UnlockContext::~UnlockContext()
{
    if(valid && relock)
    {
        wallet->setWalletLocked(true);
    }
}

void WalletModel::UnlockContext::CopyFrom(const UnlockContext& rhs)
{
    // Transfer context; old object no longer relocks wallet
    *this = rhs;
    rhs.relock = false;
}
