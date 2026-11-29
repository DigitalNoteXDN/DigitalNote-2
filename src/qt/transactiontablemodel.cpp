#include "compat.h"

#include <QList>
#include <QColor>
#include <QIcon>
#include <QDateTime>
#include <QDebug>
#include <boost/bind.hpp>

#include <limits>
#include <utility>
#include <vector>

#include "guiutil.h"
#include "transactionrecord.h"
#include "guiconstants.h"
#include "transactiondesc.h"
#include "walletmodel.h"
#include "optionsmodel.h"
#include "addresstablemodel.h"
#include "bitcoinunits.h"
#include "cwallettx.h"
#include "ctxout.h"
#include "main_extern.h"
#include "thread.h"
#include "mining.h"
#include "cblockindex.h"
#include "instantx.h"   // nCompleteTXLocks
#include "util.h"       // nInstantXDepth

#include "transactiontablemodel.h"

// v2.0.0.9 rc11: above this many separate row ranges, updateConfirmations()
// sends one whole-table refresh instead (for example a deep reorg).  Measured
// on a 54,600-row wallet: 100 single-row ranges cost 2-14 ms, so 2,000 costs
// well under a second, still far less than the whole-table refresh on a
// large wallet.  Small wallets reach the "more than half the rows" rule first.
static const int MAX_REFRESH_RANGES = 2000;

// Amount column is right-aligned it contains numbers
static int column_alignments[] = {
	    Qt::AlignLeft|Qt::AlignVCenter, /* status */
        Qt::AlignLeft|Qt::AlignVCenter, /* watchonly */
        Qt::AlignLeft|Qt::AlignVCenter, /* date */
        Qt::AlignLeft|Qt::AlignVCenter, /* type */
        Qt::AlignLeft|Qt::AlignVCenter, /* address */
        Qt::AlignRight|Qt::AlignVCenter /* amount */
    };

// Comparison operator for sort/binary search of model tx list
struct TxLessThan
{
    bool operator()(const TransactionRecord &a, const TransactionRecord &b) const
    {
        return a.hash < b.hash;
    }
    bool operator()(const TransactionRecord &a, const uint256 &b) const
    {
        return a.hash < b;
    }
    bool operator()(const uint256 &a, const TransactionRecord &b) const
    {
        return a < b.hash;
    }
};

// Private implementation
class TransactionTablePriv
{
public:
    TransactionTablePriv(CWallet *wallet, TransactionTableModel *parent) :
        wallet(wallet),
        parent(parent),
        pindexLastSeen(NULL),
        nLastTxLocks(-1)
    {
    }

    CWallet *wallet;
    TransactionTableModel *parent;

    /* v2.0.0.9 rc11: the chain tip and InstantX lock count at the last
     * updateConfirmations().  Block index entries are never freed while the
     * wallet runs, so the pointer stays valid. */
    const CBlockIndex *pindexLastSeen;
    int nLastTxLocks;

    /* v2.0.0.9 rc11: after a reorg, the first block height whose contents may
     * have changed since the last refresh; INT_MAX if there was no reorg.
     *
     * A block that leaves the main chain loses its pnext link (Reorganize,
     * main.cpp), so "the last tip we refreshed is no longer in the main chain"
     * means a reorg happened.  Walking back from that tip to the first block
     * still in the main chain gives the fork point, however many reorgs
     * happened in between.  Caller holds cs_main. */
    int reorgFromHeight() const
    {
        AssertLockHeld(cs_main);

        if (pindexLastSeen == NULL || pindexLastSeen->IsInMainChain())
        {
            return std::numeric_limits<int>::max();
        }

        const CBlockIndex *pindex = pindexLastSeen;
        while (pindex && !pindex->IsInMainChain())
        {
            pindex = pindex->pprev;
        }

        return pindex ? pindex->nHeight + 1 : 0;
    }

    /* v2.0.0.9 rc11: can this row's display change now?
     *
     * Every new block: rows whose cached status is not final (unconfirmed,
     * under the recommended confirmations, immature, conflicted, locked,
     * offline, not final yet), plus rows never computed or invalidated
     * (cur_num_blocks < 0).  Confirmed and NotAccepted rows change only
     * through a reorg.
     *
     * After a reorg (nFromHeight != INT_MAX), also every row in no block and
     * every row in a block at or above the fork.  A node refuses any block
     * 5,000 or more below its tip (Checkpoints::CheckSync), which bounds a
     * reorg.  The row's block height comes from its cached status; the cached
     * depth can include -instantxdepth, which only makes that estimate lower,
     * so the bound is widened by the same amount. */
    static bool rowMayChange(const TransactionStatus &status, int nFromHeight)
    {
        if (status.cur_num_blocks < 0)
        {
            return true;
        }

        if (status.status != TransactionStatus::Confirmed &&
            status.status != TransactionStatus::NotAccepted)
        {
            return true;
        }

        if (nFromHeight == std::numeric_limits<int>::max())
        {
            return false;
        }

        if (status.depth <= 0)
        {
            return true;
        }

        const qint64 nRowHeight = (qint64)status.cur_num_blocks - status.depth + 1;

        return nRowHeight >= (qint64)nFromHeight - nInstantXDepth;
    }

    /* v2.0.0.9 rc11: contiguous ranges [first, last] of rows that may change. */
    void rowsToRefresh(int nFromHeight, std::vector<std::pair<int, int> > &vRanges) const
    {
        int nStart = -1;

        for (int i = 0; i < cachedWallet.size(); ++i)
        {
            if (rowMayChange(cachedWallet.at(i).status, nFromHeight))
            {
                if (nStart < 0)
                {
                    nStart = i;
                }
            }
            else if (nStart >= 0)
            {
                vRanges.push_back(std::make_pair(nStart, i - 1));
                nStart = -1;
            }
        }

        if (nStart >= 0)
        {
            vRanges.push_back(std::make_pair(nStart, (int)cachedWallet.size() - 1));
        }
    }

    /* Local cache of wallet.
     * As it is in the same order as the CWallet, by definition
     * this is sorted by sha256.
     */
    QList<TransactionRecord> cachedWallet;

    /* Query entire wallet anew from core.
     */
    void refreshWallet()
    {
        qDebug() << "TransactionTablePriv::refreshWallet";
        cachedWallet.clear();
        {
            LOCK2(cs_main, wallet->cs_wallet);
			
            for(mapWallet_t::iterator it = wallet->mapWallet.begin(); it != wallet->mapWallet.end(); ++it)
            {
                if(TransactionRecord::showTransaction(it->second))
                    cachedWallet.append(TransactionRecord::decomposeTransaction(wallet, it->second));
            }
        }
    }

    /* Update our model of the wallet incrementally, to synchronize our model of the wallet
       with that of the core.

       Call with transaction that was added, removed or changed.
     */
    void updateWallet(const uint256 &hash, int status, bool showTransaction)
    {
        qDebug() << "TransactionTablePriv::updateWallet : " + QString::fromStdString(hash.ToString()) + " " + QString::number(status);

        // Find bounds of this transaction in model
        QList<TransactionRecord>::iterator lower = std::lower_bound(
            cachedWallet.begin(), cachedWallet.end(), hash, TxLessThan());
        QList<TransactionRecord>::iterator upper = std::upper_bound(
            cachedWallet.begin(), cachedWallet.end(), hash, TxLessThan());
        int lowerIndex = (lower - cachedWallet.begin());
        int upperIndex = (upper - cachedWallet.begin());
        bool inModel = (lower != upper);

        if(status == CT_UPDATED)
        {
            if(showTransaction && !inModel)
                status = CT_NEW; /* Not in model, but want to show, treat as new */
            if(!showTransaction && inModel)
                status = CT_DELETED; /* In model, but want to hide, treat as deleted */
        }

        qDebug() << "   inModel=" + QString::number(inModel) +
                    " Index=" + QString::number(lowerIndex) + "-" + QString::number(upperIndex) +
                    " showTransaction=" + QString::number(showTransaction) + " derivedStatus=" + QString::number(status);

        switch(status)
        {
        case CT_NEW:
            if(inModel)
            {
                qWarning() << "TransactionTablePriv::updateWallet : Warning: Got CT_NEW, but transaction is already in model";
                break;
            }
            if(showTransaction)
            {
                // Collected for emission AFTER the locks are released.
                // Emitting under cs_wallet would risk re-entering the
                // wallet from a directly-connected slot.
                std::vector<std::pair<QString, int> > collateralCandidates;
                {
                    LOCK2(cs_main, wallet->cs_wallet);
                    // Find transaction in wallet
                    mapWallet_t::iterator mi = wallet->mapWallet.find(hash);
                    if(mi == wallet->mapWallet.end())
                    {
                        qWarning() << "TransactionTablePriv::updateWallet : Warning: Got CT_NEW, but transaction is not in wallet";
                        break;
                    }
                    // Added -- insert at the right position
                    QList<TransactionRecord> toInsert =
                            TransactionRecord::decomposeTransaction(wallet, mi->second);
                    if(!toInsert.isEmpty()) /* only if something to insert */
                    {
                        parent->beginInsertRows(QModelIndex(), lowerIndex, lowerIndex+toInsert.size()-1);
                        int insert_idx = lowerIndex;
                        for (const TransactionRecord &rec : toInsert)
                        {
                            cachedWallet.insert(insert_idx, rec);
                            insert_idx += 1;
                        }
                        parent->endInsertRows();
                    }

                    // B1: detect masternode-collateral-shaped outputs.
                    // Criteria: exactly 2,000,000 XDN, spendable by us,
                    // not already locked.  We do the scan here while we
                    // still hold the locks and have mi->second handy.
                    const CWalletTx &wtx = mi->second;
                    const int64_t collateralSatoshis =
                        MasternodeCollateral(nBestHeight) * COIN;
                    for (unsigned int i = 0; i < wtx.vout.size(); ++i)
                    {
                        const CTxOut &out = wtx.vout[i];
                        if (out.nValue != collateralSatoshis) continue;
                        if (!(wallet->IsMine(out) & ISMINE_SPENDABLE)) continue;
                        if (wallet->IsLockedCoin(hash, i)) continue;
                        collateralCandidates.push_back(
                            std::make_pair(QString::fromStdString(hash.ToString()),
                                           static_cast<int>(i)));
                    }
                }
                // cs_main and cs_wallet released here.  Now safe to
                // drive Qt signals -- BitcoinGUI will pop the dialog,
                // call back into walletModel->lockCoin(...) which takes
                // its own locks.
                if (parent->walletModel != nullptr && !collateralCandidates.empty())
                {
                    typedef std::pair<QString, int> CandidatePair;
                    for (const CandidatePair &c : collateralCandidates)
                    {
                        parent->walletModel->emitCollateralCandidate(
                            c.first, c.second);
                    }
                }
            }
            break;
        case CT_DELETED:
            if(!inModel)
            {
                qWarning() << "TransactionTablePriv::updateWallet : Warning: Got CT_DELETED, but transaction is not in model";
                break;
            }
            // Removed -- remove entire transaction from table
            parent->beginRemoveRows(QModelIndex(), lowerIndex, upperIndex-1);
            cachedWallet.erase(lower, upper);
            parent->endRemoveRows();
            break;
        case CT_UPDATED:
            // v2.0.0.9 rc11: repaint this transaction's own rows.
            // updateConfirmations() no longer refreshes every row on every
            // block, so a change to a row whose cached status was already
            // final would otherwise not be shown until the row is redrawn.
            // Invalidating the cached status makes the next read recompute it,
            // and keeps the row in the next per-block refresh as well.
            if(inModel)
            {
                for (QList<TransactionRecord>::iterator it = lower; it != upper; ++it)
                {
                    it->status.cur_num_blocks = -1;
                }
                emit parent->dataChanged(parent->index(lowerIndex, TransactionTableModel::Status),
                                         parent->index(upperIndex - 1, TransactionTableModel::Amount));
            }
            break;
        }
    }

    int size()
    {
        return cachedWallet.size();
    }

    TransactionRecord *index(int idx)
    {
        if(idx >= 0 && idx < cachedWallet.size())
        {
            TransactionRecord *rec = &cachedWallet[idx];

            // Get required locks upfront. This avoids the GUI from getting
            // stuck if the core is holding the locks for a longer time - for
            // example, during a wallet rescan.
            //
            // If a status update is needed (blocks came in since last check),
            //  update the status of this transaction from the wallet. Otherwise,
            // simply re-use the cached status.
            TRY_LOCK(cs_main, lockMain);
            if(lockMain)
            {
                TRY_LOCK(wallet->cs_wallet, lockWallet);
                if(lockWallet && rec->statusUpdateNeeded())
                {
                    mapWallet_t::iterator mi = wallet->mapWallet.find(rec->hash);

                    if(mi != wallet->mapWallet.end())
                    {
                        rec->updateStatus(mi->second);
                    }
                }
            }
            return rec;
        }

        return 0;
    }

    QString describe(TransactionRecord *rec, int unit)
    {
        {
            LOCK2(cs_main, wallet->cs_wallet);
            mapWallet_t::iterator mi = wallet->mapWallet.find(rec->hash);
            if(mi != wallet->mapWallet.end())
            {
                return TransactionDesc::toHTML(wallet, mi->second, rec, unit);
            }
        }
        return QString("");
    }
};

TransactionTableModel::TransactionTableModel(CWallet* wallet, WalletModel *parent):
        QAbstractTableModel(parent),
        wallet(wallet),
        walletModel(parent),
        priv(new TransactionTablePriv(wallet, this))
{
    columns << QString() <<  QString() << tr("Date") << tr("Type") << tr("Address") << DigitalNoteUnits::getAmountColumnTitle(walletModel->getOptionsModel()->getDisplayUnit());

    priv->refreshWallet();

    connect(walletModel->getOptionsModel(), SIGNAL(displayUnitChanged(int)), this, SLOT(updateDisplayUnit()));

    subscribeToCoreSignals();
}

TransactionTableModel::~TransactionTableModel()
{
	unsubscribeFromCoreSignals();
    delete priv;
}

/** Updates the column title to "Amount (DisplayUnit)" and emits headerDataChanged() signal for table headers to react. */
void TransactionTableModel::updateAmountColumnTitle()
{
	columns[Amount] = DigitalNoteUnits::getAmountColumnTitle(walletModel->getOptionsModel()->getDisplayUnit());
	emit headerDataChanged(Qt::Horizontal,Amount,Amount);
}

void TransactionTableModel::updateTransaction(const QString &hash, int status, bool showTransaction)
{
    uint256 updated;
    updated.SetHex(hash.toStdString());

    priv->updateWallet(updated, status, showTransaction);
}

bool TransactionTableModel::confirmationsUpdateNeeded() const
{
    AssertLockHeld(cs_main);

    return priv->pindexLastSeen != pindexBest || priv->nLastTxLocks != nCompleteTXLocks;
}

void TransactionTableModel::updateConfirmations()
{
    // A new chain tip, a reorg, or a new InstantX lock since the last call.
    // Called from WalletModel::pollBalanceChanged with cs_main held.
    //
    // v2.0.0.9 rc11: refresh only the rows whose display can still change
    // (TransactionTablePriv::rowMayChange).  Until rc11 this refreshed every
    // row on every block.  Both filter proxies (Overview, Transactions tab)
    // are dynamic, so each re-checked every row, and the Overview one also
    // re-checked the sort order: measured 4-9 s per block on a 54,600-row
    // wallet, with the GUI thread holding cs_main and cs_wallet throughout
    // (rc11 toast-freeze probe, M2-DEVOPS, 2026-11-23).
    AssertLockHeld(cs_main);

    const int nFromHeight = priv->reorgFromHeight();
    priv->pindexLastSeen = pindexBest;
    priv->nLastTxLocks = nCompleteTXLocks;

    if (priv->size() <= 0)
    {
        return;
    }

    std::vector<std::pair<int, int> > vRanges;
    priv->rowsToRefresh(nFromHeight, vRanges);

    int nRows = 0;
    for (const std::pair<int, int> &range : vRanges)
    {
        nRows += range.second - range.first + 1;
    }

    if ((int)vRanges.size() > MAX_REFRESH_RANGES || nRows * 2 > priv->size())
    {
        // Start-up (no row computed yet) or a deep reorg: the old whole-table
        // refresh, Status and ToAddress columns as before.
        emit dataChanged(index(0, Status), index(priv->size()-1, Status));
        emit dataChanged(index(0, ToAddress), index(priv->size()-1, ToAddress));
        return;
    }

    for (const std::pair<int, int> &range : vRanges)
    {
        emit dataChanged(index(range.first, Status), index(range.second, Amount));
    }
}

int TransactionTableModel::rowCount(const QModelIndex &parent) const
{
    Q_UNUSED(parent);
    return priv->size();
}

int TransactionTableModel::columnCount(const QModelIndex &parent) const
{
    Q_UNUSED(parent);
    return columns.length();
}

QString TransactionTableModel::formatTxStatus(const TransactionRecord *wtx) const
{
    QString status;

    switch(wtx->status.status)
    {
    case TransactionStatus::OpenUntilBlock:
        status = tr("Open for %n more block(s)","",wtx->status.open_for);
        break;
    case TransactionStatus::OpenUntilDate:
        status = tr("Open until %1").arg(GUIUtil::dateTimeStr(wtx->status.open_for));
        break;
    case TransactionStatus::Offline:
        status = tr("Offline");
        break;
    case TransactionStatus::Unconfirmed:
        status = tr("Unconfirmed");
        break;
    case TransactionStatus::Confirming:
        status = tr("Confirming (%1 of %2 recommended confirmations)").arg(wtx->status.depth).arg(TransactionRecord::RecommendedNumConfirmations);
        break;
    case TransactionStatus::Confirmed:
        status = tr("Confirmed (%1 confirmations)").arg(wtx->status.depth);
        break;
    case TransactionStatus::Conflicted:
        status = tr("Conflicted");
        break;
    case TransactionStatus::Locked:
        status = tr("Locked (InstantX)");	// v2.0.0.9 rc10
        break;
    case TransactionStatus::Immature:
        status = tr("Immature (%1 confirmations, will be available after %2)").arg(wtx->status.depth).arg(wtx->status.depth + wtx->status.matures_in);
        break;
    case TransactionStatus::MaturesWarning:
        status = tr("This block was not received by any other nodes and will probably not be accepted!");
        break;
    case TransactionStatus::NotAccepted:
        status = tr("Generated but not accepted");
        break;
    }

    return status;
}

QString TransactionTableModel::formatTxDate(const TransactionRecord *wtx) const
{
    if(wtx->time)
    {
        return GUIUtil::dateTimeStr(wtx->time);
    }
    return QString();
}

/* Look up address in address book, if found return label (address)
   otherwise just return (address)
 */
QString TransactionTableModel::lookupAddress(const std::string &address, bool tooltip) const
{
    QString label = walletModel->getAddressTableModel()->labelForAddress(QString::fromStdString(address));
    QString description;
    if(!label.isEmpty())
    {
        description += label + QString(" ");
    }
    if(label.isEmpty() || tooltip)
    {
        description += QString("(") + QString::fromStdString(address) + QString(")");
    }
    return description;
}

QString TransactionTableModel::formatTxType(const TransactionRecord *wtx) const
{
    switch(wtx->type)
    {
    case TransactionRecord::RecvWithAddress:
        return tr("Received with");
    case TransactionRecord::RecvFromOther:
        return tr("Received from");
    case TransactionRecord::RecvWithMNengine:
        return tr("Received via MNengine");
    case TransactionRecord::SendToAddress:
    case TransactionRecord::SendToOther:
        return tr("Sent to");
    case TransactionRecord::SendToSelf:
        return tr("Payment to yourself");
    case TransactionRecord::Generated:
        return tr("Mined");
    case TransactionRecord::MNengineCollateralPayment:
        return tr("MNengine Collateral Payment");
    case TransactionRecord::MNengineMakeCollaterals:
        return tr("MNengine Make Collateral Inputs");
    case TransactionRecord::Darksent:
        return tr("Darksent");

    default:
        return QString();
    }
}

QVariant TransactionTableModel::txAddressDecoration(const TransactionRecord *wtx) const
{
    switch(wtx->type)
    {
    case TransactionRecord::Generated:
        return QIcon(fUseDarkTheme ? ":/icons/dark/tx_mined" : ":/icons/tx_mined");
    case TransactionRecord::RecvWithMNengine:
    case TransactionRecord::RecvWithAddress:
    case TransactionRecord::RecvFromOther:
        return QIcon(fUseDarkTheme ? ":/icons/dark/tx_input" : ":/icons/tx_input");
    case TransactionRecord::SendToAddress:
    case TransactionRecord::SendToOther:
        return QIcon(fUseDarkTheme ? ":/icons/dark/tx_output" : ":/icons/tx_output");
    default:
        return QIcon(fUseDarkTheme ? ":/icons/dark/tx_inout" : ":/icons/tx_inout");
    }
}

QString TransactionTableModel::formatTxToAddress(const TransactionRecord *wtx, bool tooltip) const
{
    QString watchAddress;
    if (tooltip) {
        // Mark transactions involving watch-only addresses by adding " (watch-only)"
        watchAddress = wtx->involvesWatchAddress ? QString(" (") + tr("watch-only") + QString(")") : "";
    }

    switch(wtx->type)
    {
    case TransactionRecord::RecvFromOther:
        return QString::fromStdString(wtx->address) + watchAddress;
    case TransactionRecord::RecvWithAddress:
    case TransactionRecord::RecvWithMNengine:
    case TransactionRecord::SendToAddress:
    case TransactionRecord::Generated:
    case TransactionRecord::Darksent:
        return lookupAddress(wtx->address, tooltip) + watchAddress;
    case TransactionRecord::SendToOther:
        return QString::fromStdString(wtx->address) + watchAddress;
    case TransactionRecord::SendToSelf:
    default:
        return tr("(n/a)") + watchAddress;
    }
}

QVariant TransactionTableModel::addressColor(const TransactionRecord *wtx) const
{
    // Show addresses without label in a less visible color
    switch(wtx->type)
    {
    case TransactionRecord::RecvWithAddress:
    case TransactionRecord::SendToAddress:
    case TransactionRecord::Generated:
        {
        QString label = walletModel->getAddressTableModel()->labelForAddress(QString::fromStdString(wtx->address));
        if(label.isEmpty())
            return COLOR_BAREADDRESS;
        } break;
    case TransactionRecord::SendToSelf:
        return COLOR_BAREADDRESS;
    default:
        break;
    }
    return QVariant();
}

QString TransactionTableModel::formatTxAmount(const TransactionRecord *wtx, bool showUnconfirmed) const
{
    QString str = DigitalNoteUnits::format(walletModel->getOptionsModel()->getDisplayUnit(), wtx->credit + wtx->debit);
    if(showUnconfirmed)
    {
        if(!wtx->status.countsForBalance)
        {
            str = QString("[") + str + QString("]");
        }
    }
    return QString(str);
}

QVariant TransactionTableModel::txStatusDecoration(const TransactionRecord *wtx) const
{
    switch(wtx->status.status)
    {
    case TransactionStatus::OpenUntilBlock:
    case TransactionStatus::OpenUntilDate:
        return QColor(64,64,255);
    case TransactionStatus::Offline:
        return QColor(192,192,192);
    case TransactionStatus::Unconfirmed:
        return QIcon(":/icons/transaction_0");
    case TransactionStatus::Confirming:
        switch(wtx->status.depth)
        {
        case 1: return QIcon(":/icons/transaction_1");
        case 2: return QIcon(":/icons/transaction_2");
        case 3: return QIcon(":/icons/transaction_3");
        case 4: return QIcon(":/icons/transaction_4");
        default: return QIcon(":/icons/transaction_5");
        };
    case TransactionStatus::Confirmed:
        return QIcon(":/icons/transaction_confirmed");
    case TransactionStatus::Conflicted:
        return QIcon(":/icons/transaction_conflicted");
    case TransactionStatus::Locked:
        // v2.0.0.9 rc10; rc12: was ":/icons/lock_closed", the status bar's
        // WHITE lock, invisible on an unselected row.  This one is the same
        // shape in the purple of the clock and tick icons in this column.
        return QIcon(":/icons/lock_closed_status");
    case TransactionStatus::Immature: {
        int total = wtx->status.depth + wtx->status.matures_in;
        int part = (wtx->status.depth * 4 / total) + 1;
        return QIcon(QString(":/icons/transaction_%1").arg(part));
        }
    case TransactionStatus::MaturesWarning:
    case TransactionStatus::NotAccepted:
        return QIcon(":/icons/transaction_0");
    }
    return QColor(0,0,0);
}

QVariant TransactionTableModel::txWatchonlyDecoration(const TransactionRecord *wtx) const
{
    if (wtx->involvesWatchAddress)
        return QIcon(":/icons/eye");
    else
        return QVariant();
}

QString TransactionTableModel::formatTooltip(const TransactionRecord *rec) const
{
    QString tooltip = formatTxStatus(rec) + QString("\n") + formatTxType(rec);
    if(rec->type==TransactionRecord::RecvFromOther || rec->type==TransactionRecord::SendToOther ||
       rec->type==TransactionRecord::SendToAddress || rec->type==TransactionRecord::RecvWithAddress)
    {
        tooltip += QString(" ") + formatTxToAddress(rec, true);
    }
    return tooltip;
}

QVariant TransactionTableModel::data(const QModelIndex &index, int role) const
{
    if(!index.isValid())
        return QVariant();
    TransactionRecord *rec = static_cast<TransactionRecord*>(index.internalPointer());

    switch(role)
    {
    case Qt::DecorationRole:
        switch(index.column())
        {
        case Status:
            return txStatusDecoration(rec);
        case Watchonly:
            return txWatchonlyDecoration(rec);
        case ToAddress:
            return txAddressDecoration(rec);
        }
        break;
    case Qt::DisplayRole:
        switch(index.column())
        {
        case Date:
            return formatTxDate(rec);
        case Type:
            return formatTxType(rec);
        case ToAddress:
            return formatTxToAddress(rec, false);
        case Amount:
            return formatTxAmount(rec);
        }
        break;
    case Qt::EditRole:
        // Edit role is used for sorting, so return the unformatted values
        switch(index.column())
        {
        case Status:
            return QString::fromStdString(rec->status.sortKey);
        case Date:
            return rec->time;
        case Type:
            return formatTxType(rec);
        case Watchonly:
            return (rec->involvesWatchAddress ? 1 : 0);
        case ToAddress:
            return formatTxToAddress(rec, true);
        case Amount:
            return qint64(rec->credit + rec->debit);
        }
        break;
    case Qt::ToolTipRole:
        return formatTooltip(rec);
    case Qt::TextAlignmentRole:
        return column_alignments[index.column()];
    case Qt::ForegroundRole:
        // Non-confirmed (but not immature) as transactions are grey
        if(!rec->status.countsForBalance && rec->status.status != TransactionStatus::Immature)
        {
            return COLOR_UNCONFIRMED;
        }
        if(index.column() == Amount && (rec->credit+rec->debit) < 0)
        {
            return COLOR_NEGATIVE;
        }
        if(index.column() == Amount && rec->type != TransactionRecord::Generated && (rec->credit+rec->debit) > 0)
        {
            return fUseDarkTheme ? QColor(0, 255, 0) : QColor(0, 128, 0);
        }
        if(index.column() == ToAddress)
        {
            return addressColor(rec);
        }
        break;
    case TypeRole:
        return rec->type;
    case DateRole:
        return QDateTime::fromSecsSinceEpoch(static_cast<uint>(rec->time));
    case WatchonlyRole:
        return rec->involvesWatchAddress;
    case WatchonlyDecorationRole:
        return txWatchonlyDecoration(rec);
    case LongDescriptionRole:
        return priv->describe(rec, walletModel->getOptionsModel()->getDisplayUnit());
    case AddressRole:
        return QString::fromStdString(rec->address);
    case LabelRole:
        return walletModel->getAddressTableModel()->labelForAddress(QString::fromStdString(rec->address));
    case AmountRole:
        return qint64(rec->credit + rec->debit);
    case TxIDRole:
        return rec->getTxID();
    case TxHashRole:
        return QString::fromStdString(rec->hash.ToString());
    case ConfirmedRole:
        return rec->status.countsForBalance;
    case FormattedAmountRole:
        // Used for copy/export, so don't include separators
        return formatTxAmount(rec, false);
    case StatusRole:
        return rec->status.status;
    }
    return QVariant();
}

QVariant TransactionTableModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if(orientation == Qt::Horizontal)
    {
        if(role == Qt::DisplayRole)
        {
            return columns[section];
        }
        else if (role == Qt::TextAlignmentRole)
        {
            return column_alignments[section];
        } else if (role == Qt::ToolTipRole)
        {
            switch(section)
            {
            case Status:
                return tr("Transaction status. Hover over this field to show number of confirmations.");
            case Date:
                return tr("Date and time that the transaction was received.");
            case Type:
                return tr("Type of transaction.");
            case Watchonly:
                return tr("Whether or not a watch-only address is involved in this transaction.");
            case ToAddress:
                return tr("Destination address of transaction.");
            case Amount:
                return tr("Amount removed from or added to balance.");
            }
        }
    }
    return QVariant();
}

QModelIndex TransactionTableModel::index(int row, int column, const QModelIndex &parent) const
{
    Q_UNUSED(parent);
    TransactionRecord *data = priv->index(row);
    if(data)
    {
        return createIndex(row, column, priv->index(row));
    }
    return QModelIndex();
}

void TransactionTableModel::updateDisplayUnit()
{
    // emit dataChanged to update Amount column with the current unit
    updateAmountColumnTitle();
    emit dataChanged(index(0, Amount), index(priv->size()-1, Amount));
}

// queue notifications to show a non freezing progress dialog e.g. for rescan
struct TransactionNotification
{
public:
    TransactionNotification() {}
    TransactionNotification(uint256 hash, ChangeType status, bool showTransaction):
        hash(hash), status(status), showTransaction(showTransaction) {}

    void invoke(QObject *ttm)
    {
        QString strHash = QString::fromStdString(hash.GetHex());
        qDebug() << "NotifyTransactionChanged : " + strHash + " status= " + QString::number(status);
        QMetaObject::invokeMethod(ttm, "updateTransaction", Qt::QueuedConnection,
                                  Q_ARG(QString, strHash),
                                  Q_ARG(int, status),
                                  Q_ARG(bool, showTransaction));
    }
private:
    uint256 hash;
    ChangeType status;
    bool showTransaction;
};

static bool fQueueNotifications = false;
static std::vector< TransactionNotification > vQueueNotifications;

static void NotifyTransactionChanged(TransactionTableModel *ttm, CWallet *wallet, const uint256 &hash, ChangeType status)
{
    // Find transaction in wallet
    mapWallet_t::iterator mi = wallet->mapWallet.find(hash);
    // Determine whether to show transaction or not (determine this here so that no relocking is needed in GUI thread)
    bool inWallet = mi != wallet->mapWallet.end();
    bool showTransaction = (inWallet && TransactionRecord::showTransaction(mi->second));

    TransactionNotification notification(hash, status, showTransaction);

    if (fQueueNotifications)
    {
        vQueueNotifications.push_back(notification);
        return;
    }
    notification.invoke(ttm);
}

static void ShowProgress(TransactionTableModel *ttm, const std::string &title, int nProgress)
{
    if (nProgress == 0)
        fQueueNotifications = true;

    if (nProgress == 100)
    {
        fQueueNotifications = false;
        // Drain all queued notifications.  Note: any
        // setProcessingQueuedTransactions calls would target ttm,
        // which doesn't have that slot -- the flag lives on
        // walletmodel and is managed there directly by walletmodel's
        // ShowProgress(0/100) handler so it stays true throughout
        // BOTH this drain (which fires first in boost-signal
        // registration order) and walletmodel's own drain.
        for (unsigned int i = 0; i < vQueueNotifications.size(); ++i)
        {
            vQueueNotifications[i].invoke(ttm);
        }
        std::vector<TransactionNotification >().swap(vQueueNotifications); // clear
    }
}

void TransactionTableModel::subscribeToCoreSignals()
{
    // Connect signals to wallet
    wallet->NotifyTransactionChanged.connect(
		boost::bind(
			&NotifyTransactionChanged,
			this,
			boost::placeholders::_1,
			boost::placeholders::_2, 
			boost::placeholders::_3
		)
	);
    
	wallet->ShowProgress.connect(
		boost::bind(
			&ShowProgress,
			this,
			boost::placeholders::_1,
			boost::placeholders::_2
		)
	);
}

void TransactionTableModel::unsubscribeFromCoreSignals()
{
    // Disconnect signals from wallet
    wallet->NotifyTransactionChanged.disconnect(
		boost::bind(
			&NotifyTransactionChanged,
			this,
			boost::placeholders::_1,
			boost::placeholders::_2,
			boost::placeholders::_3
		)
	);
    
	wallet->ShowProgress.disconnect(
		boost::bind(
			&ShowProgress,
			this,
			boost::placeholders::_1,
			boost::placeholders::_2
		)
	);
}