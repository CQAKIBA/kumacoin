#include "overviewpage.h"
#include "ui_overviewpage.h"

#include "walletmodel.h"
#include "bitcoinunits.h"
#include "optionsmodel.h"
#include "transactiontablemodel.h"
#include "transactionfilterproxy.h"
#include "guiutil.h"
#include "guiconstants.h"
#include "askpassphrasedialog.h"
#include "net.h"

#include <QAbstractItemDelegate>
#include <QPainter>
#include <QFontDatabase>
#include <QLocale>
#include <QTimer>

#define DECORATION_SIZE 64
#define NUM_ITEMS 6

class TxViewDelegate : public QAbstractItemDelegate
{
    Q_OBJECT
public:
    TxViewDelegate(): QAbstractItemDelegate(), unit(BitcoinUnits::BTC)
    {

    }

    inline void paint(QPainter *painter, const QStyleOptionViewItem &option,
                      const QModelIndex &index ) const
    {
        painter->save();

        QIcon icon = qvariant_cast<QIcon>(index.data(Qt::DecorationRole));
        QRect mainRect = option.rect;
        QRect decorationRect(mainRect.topLeft(), QSize(DECORATION_SIZE, DECORATION_SIZE));
        int xspace = DECORATION_SIZE + 8;
        int ypad = 6;
        int halfheight = (mainRect.height() - 2*ypad)/2;
        QRect amountRect(mainRect.left() + xspace, mainRect.top()+ypad, mainRect.width() - xspace, halfheight);
        QRect addressRect(mainRect.left() + xspace, mainRect.top()+ypad+halfheight, mainRect.width() - xspace, halfheight);
        icon.paint(painter, decorationRect);

        QDateTime date = index.data(TransactionTableModel::DateRole).toDateTime();
        QString address = index.data(Qt::DisplayRole).toString();
        qint64 amount = index.data(TransactionTableModel::AmountRole).toLongLong();
        bool confirmed = index.data(TransactionTableModel::ConfirmedRole).toBool();
        QVariant value = index.data(Qt::ForegroundRole);
        QColor foreground = option.palette.color(QPalette::Text);
        if(value.canConvert<QColor>())
        {
            foreground = qvariant_cast<QColor>(value);
        }

        painter->setPen(foreground);
        painter->drawText(addressRect, Qt::AlignLeft|Qt::AlignVCenter, address);

        if(amount < 0)
        {
            foreground = COLOR_NEGATIVE;
        }
        else if(!confirmed)
        {
            foreground = COLOR_UNCONFIRMED;
        }
        else
        {
            foreground = option.palette.color(QPalette::Text);
        }
        painter->setPen(foreground);
        QString amountText = BitcoinUnits::formatWithUnit(unit, amount, true);
        if(!confirmed)
        {
            amountText = QString("[") + amountText + QString("]");
        }
        painter->drawText(amountRect, Qt::AlignRight|Qt::AlignVCenter, amountText);

        painter->setPen(option.palette.color(QPalette::Text));
        painter->drawText(amountRect, Qt::AlignLeft|Qt::AlignVCenter, GUIUtil::dateTimeStr(date));

        painter->restore();
    }

    inline QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const
    {
        return QSize(DECORATION_SIZE, DECORATION_SIZE);
    }

    int unit;

};
#include "overviewpage.moc"

OverviewPage::OverviewPage(QWidget *parent) :
    QWidget(parent),
    ui(new Ui::OverviewPage),
    model(nullptr),
    currentBalance(-1),
    currentStake(0),
    currentUnconfirmedBalance(-1),
    currentImmatureBalance(-1),
    txdelegate(new TxViewDelegate()),
    filter(0)
{
    ui->setupUi(this);
    ui->ipv6RouteWarning->hide();
#ifdef Q_OS_WIN
    QTimer *ipv6RouteTimer = new QTimer(this);
    connect(ipv6RouteTimer, &QTimer::timeout, this, &OverviewPage::updateIPv6RouteWarning);
    updateIPv6RouteWarning();
    ipv6RouteTimer->start(15000);
#endif
#if QT_VERSION >= QT_VERSION_CHECK(5, 2, 0)
    ui->networkChainSummary->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
#else
    QFont summaryFont = ui->networkChainSummary->font();
    summaryFont.setStyleHint(QFont::TypeWriter);
    ui->networkChainSummary->setFont(summaryFont);
#endif
    QTimer *summaryTimer = new QTimer(this);
    connect(summaryTimer, SIGNAL(timeout()), this, SLOT(updateNetworkChainSummary()));
    updateNetworkChainSummary();
    summaryTimer->start(2000);

    // Recent transactions
    ui->listTransactions->setItemDelegate(txdelegate);
    ui->listTransactions->setIconSize(QSize(DECORATION_SIZE, DECORATION_SIZE));
    ui->listTransactions->setMinimumHeight(NUM_ITEMS * (DECORATION_SIZE + 2));
    ui->listTransactions->setAttribute(Qt::WA_MacShowFocusRect, false);

    connect(ui->listTransactions, SIGNAL(clicked(QModelIndex)), this, SLOT(handleTransactionClicked(QModelIndex)));

    // init "out of sync" warning labels
    ui->labelWalletStatus->setText("(" + tr("out of sync") + ")");
    ui->labelTransactionsStatus->setText("(" + tr("out of sync") + ")");

    // start with displaying the "out of sync" warnings
    showOutOfSyncWarning(true);
}

#ifdef Q_OS_WIN
void OverviewPage::updateIPv6RouteWarning()
{
    unsigned long interfaceIndex = 0;
    const WinIPv6RouteState state = GetWinIPv6RouteState(interfaceIndex);
    if (state == ipv6RouteState && interfaceIndex == ipv6WarningInterface)
        return;

    const bool missing = state == WinIPv6RouteState::DefaultRouteMissing;
    if (missing)
    {
        OutputDebugStringF("IPv6 route check: no default route with an active RA-derived address (interface=%lu)\n",
                           interfaceIndex);
    }
    else if (ipv6RouteState == WinIPv6RouteState::DefaultRouteMissing)
    {
        if (state == WinIPv6RouteState::DefaultRoutePresent)
            OutputDebugStringF("IPv6 route check: default route is now present\n");
        else if (state == WinIPv6RouteState::NoAdvertisementAddress)
            OutputDebugStringF("IPv6 route check: active RA-derived address is no longer present\n");
        else
            OutputDebugStringF("IPv6 route check: Windows IPv6 state is unavailable\n");
    }

    ipv6RouteState = state;
    ipv6WarningInterface = interfaceIndex;
    ui->ipv6RouteWarning->setVisible(missing);
}
#endif

void OverviewPage::updateNetworkChainSummary()
{
    int ipv4In = 0, ipv4Out = 0, ipv6In = 0, ipv6Out = 0;
    int otherIn = 0, otherOut = 0;
    {
        TRY_LOCK(cs_vNodes, nodesLock);
        if(!nodesLock)
            return;
        for(const CNode *node : vNodes)
        {
            if(node->addr.IsValid() && node->addr.IsIPv4())
                ++(node->fInbound ? ipv4In : ipv4Out);
            else if(node->addr.IsValid() && node->addr.IsIPv6())
                ++(node->fInbound ? ipv6In : ipv6Out);
            else
                ++(node->fInbound ? otherIn : otherOut);
        }
    }

    const QLocale numbers(QLocale::English, QLocale::UnitedStates);
    networkSummary = tr("Network IN / OUT\nIPv4: %1 / %2    IPv6: %3 / %4    Other: %5 / %6")
        .arg(numbers.toString(ipv4In)).arg(numbers.toString(ipv4Out))
        .arg(numbers.toString(ipv6In)).arg(numbers.toString(ipv6Out))
        .arg(numbers.toString(otherIn)).arg(numbers.toString(otherOut));
    refreshNetworkChainLabel();
}

void OverviewPage::setChainSummary(int current, int estimate, const QDateTime &lastBlock)
{
    const QLocale numbers(QLocale::English, QLocale::UnitedStates);
    const QString estimateText = estimate > 0 ? numbers.toString(estimate) : tr("N/A");
    const QString currentText = current >= 0 ? numbers.toString(current) : QString("-");
    const int width = qMax(estimateText.size(), currentText.size());
    QString tipTime;
    if(lastBlock.isValid())
        tipTime = QString(" (%1 JST)").arg(lastBlock.toUTC().addSecs(9 * 3600).toString("yyyy/MM/dd HH:mm:ss"));
    chainSummary = tr("Block chain\nEstimate: %1\nCurrent : %2%3")
        .arg(estimateText, width).arg(currentText, width).arg(tipTime);
    refreshNetworkChainLabel();
}

void OverviewPage::refreshNetworkChainLabel()
{
    const QString utxoCount = model && model->hasBalanceResult()
        ? QLocale(QLocale::English, QLocale::UnitedStates).toString(model->getUtxoCount())
        : QString("-");
    const QString summary = networkSummary + "\n" + chainSummary + "\n" + tr("UTXO    : %1").arg(utxoCount);
    if(ui->networkChainSummary->text() != summary)
        ui->networkChainSummary->setText(summary);
}

void OverviewPage::handleTransactionClicked(const QModelIndex &index)
{
    if(filter)
        emit transactionClicked(filter->mapToSource(index));
}

OverviewPage::~OverviewPage()
{
    delete ui;
}

void OverviewPage::setBalance(qint64 balance, qint64 stake, qint64 unconfirmedBalance, qint64 immatureBalance)
{
    int unit = model->getOptionsModel()->getDisplayUnit();
    currentBalance = balance;
    currentStake = stake;
    currentUnconfirmedBalance = unconfirmedBalance;
    currentImmatureBalance = immatureBalance;
    setBalanceCalculationState(balanceCalculationState);
    ui->labelStake->setText(BitcoinUnits::formatWithUnit(unit, stake));
    ui->labelUnconfirmed->setText(BitcoinUnits::formatWithUnit(unit, unconfirmedBalance));
    ui->labelImmature->setText(BitcoinUnits::formatWithUnit(unit, immatureBalance));

    // only show immature (newly mined) balance if it's non-zero, so as not to complicate things
    // for the non-mining users
    bool showImmature = immatureBalance != 0;
    ui->labelImmature->setVisible(showImmature);
    ui->labelImmatureText->setVisible(showImmature);
    refreshNetworkChainLabel();
}

void OverviewPage::setBalanceCalculationState(const QString &state)
{
    balanceCalculationState = state;
    QString text = model->hasBalanceResult()
        ? BitcoinUnits::formatWithUnit(model->getOptionsModel()->getDisplayUnit(), currentBalance)
        : QString("-.--");
    if(!state.isEmpty())
        text += QString(" [%1]").arg(state);
    ui->labelBalance->setText(text);
}

void OverviewPage::setNumTransactions(int count)
{
    ui->labelNumTransactions->setText(QLocale::system().toString(count));
}

void OverviewPage::unlockWallet()
{
    if(model->getEncryptionStatus() == WalletModel::Locked)
    {
        AskPassphraseDialog dlg(AskPassphraseDialog::Unlock, this);
        dlg.setModel(model);
        if(dlg.exec() == QDialog::Accepted)
        {
            //ui->unlockWalletButton->setText(QString("Lock wallet"));
        }
    }
    else
    {
        model->setWalletLocked(true);
        //ui->unlockWalletButton->setText(QString("Unlock wallet"));
    }
}

void OverviewPage::setModel(WalletModel *model)
{
    this->model = model;
    if(model && model->getOptionsModel())
    {
        // Set up transaction list
        filter = new TransactionFilterProxy();
        TransactionTableModel *transactionModel = model->getTransactionTableModel();
        filter->setDynamicSortFilter(!transactionModel->isRefreshing());
        filter->setSourceModel(transactionModel);
        filter->setLimit(NUM_ITEMS);
        filter->setSortRole(Qt::EditRole);
        if(!transactionModel->isRefreshing())
            filter->sort(TransactionTableModel::Status, Qt::DescendingOrder);

        connect(transactionModel, SIGNAL(confirmationsChanged()),
                this, SLOT(transactionModelConfirmationsChanged()));
        connect(transactionModel, SIGNAL(refreshCompleted()),
                this, SLOT(transactionModelRefreshCompleted()));
        connect(transactionModel, &TransactionTableModel::historyReloadStarted, this, [this]() {
            filter->setDynamicSortFilter(false);
            filter->sort(-1);
        });

        ui->listTransactions->setModel(filter);
        ui->listTransactions->setModelColumn(TransactionTableModel::ToAddress);

        // Keep up to date with wallet
        balanceCalculationState = tr("計算待ち");
        connect(model, SIGNAL(balanceCalculationStateChanged(QString)),
                this, SLOT(setBalanceCalculationState(QString)));
        setBalance(model->getBalance(), model->getStake(), model->getUnconfirmedBalance(), model->getImmatureBalance());
        connect(model, SIGNAL(balanceChanged(qint64, qint64, qint64, qint64)), this, SLOT(setBalance(qint64, qint64, qint64, qint64)));

        setNumTransactions(model->getNumTransactions());
        connect(model, SIGNAL(numTransactionsChanged(int)), this, SLOT(setNumTransactions(int)));

        connect(model->getOptionsModel(), SIGNAL(displayUnitChanged(int)), this, SLOT(updateDisplayUnit()));
        // Unlock wallet button
        WalletModel::EncryptionStatus status = model->getEncryptionStatus();
        if(status == WalletModel::Unencrypted)
        {
            //ui->unlockWalletButton->setDisabled(true);
        }
        //connect(ui->unlockWalletButton, SIGNAL(clicked()), this, SLOT(unlockWallet()));
    }

    // update the display unit, to not use the default ("BTC")
    updateDisplayUnit();
}

void OverviewPage::transactionModelConfirmationsChanged()
{
    ui->listTransactions->viewport()->update();
}

void OverviewPage::transactionModelRefreshCompleted()
{
    filter->sort(TransactionTableModel::Status, Qt::DescendingOrder);
    filter->setDynamicSortFilter(true);
}

void OverviewPage::updateDisplayUnit()
{
    if(model && model->getOptionsModel())
    {
        if(currentBalance != -1)
            setBalance(currentBalance, model->getStake(), currentUnconfirmedBalance, currentImmatureBalance);

        // Update txdelegate->unit with the current unit
        txdelegate->unit = model->getOptionsModel()->getDisplayUnit();

        ui->listTransactions->update();
    }
}

void OverviewPage::showOutOfSyncWarning(bool fShow)
{
    ui->labelWalletStatus->setVisible(fShow);
    ui->labelTransactionsStatus->setVisible(fShow);
}
