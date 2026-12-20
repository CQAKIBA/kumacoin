#ifndef OVERVIEWPAGE_H
#define OVERVIEWPAGE_H

#include <QWidget>

#ifdef Q_OS_WIN
#include "winipv6route.h"
#endif

QT_BEGIN_NAMESPACE
class QModelIndex;
class QDateTime;
QT_END_NAMESPACE

namespace Ui {
    class OverviewPage;
}
class WalletModel;
class TxViewDelegate;
class TransactionFilterProxy;

/** Overview ("home") page widget */
class OverviewPage : public QWidget
{
    Q_OBJECT

public:
    explicit OverviewPage(QWidget *parent = 0);
    ~OverviewPage();

    void setModel(WalletModel *model);
    void showOutOfSyncWarning(bool fShow);
    void setChainSummary(int current, int estimate, const QDateTime &lastBlock);

public slots:
    void setBalance(qint64 balance, qint64 stake, qint64 unconfirmedBalance, qint64 immatureBalance);
    void setNumTransactions(int count);
    void unlockWallet();

signals:
    void transactionClicked(const QModelIndex &index);

private:
    Ui::OverviewPage *ui;
    WalletModel *model;
    qint64 currentBalance;
    qint64 currentStake;
    QString balanceCalculationState;
    QString networkSummary;
    QString chainSummary;
    void refreshNetworkChainLabel();
#ifdef Q_OS_WIN
    void updateIPv6RouteWarning();
    WinIPv6RouteState ipv6RouteState = WinIPv6RouteState::Unavailable;
    unsigned long ipv6WarningInterface = 0;
#endif
    qint64 currentUnconfirmedBalance;
    qint64 currentImmatureBalance;

    TxViewDelegate *txdelegate;
    TransactionFilterProxy *filter;

private slots:
    void updateNetworkChainSummary();
    void setBalanceCalculationState(const QString &state);
    void updateDisplayUnit();
    void handleTransactionClicked(const QModelIndex &index);
    void transactionModelConfirmationsChanged();
    void transactionModelRefreshCompleted();
};

#endif // OVERVIEWPAGE_H
