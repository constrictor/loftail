// loftail — a desktop viewer for log4cplus logs.
// Copyright (C) 2026 Valentyn Pavliuchenko
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "RemoteBrowserDialog.h"

#include "DiscoveryBrowser.h"
#include "OpenRemoteDialog.h"
#include "RecentRemotes.h"
#include "RemoteLocation.h"
#include "RemoteParametersDialog.h"
#include "UiColors.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>

namespace loftail {

namespace {

// What a row is. A GROUP row and a STATUS row are never chosen; a device and a saved host are.
enum RowKind { GroupRow = 1, StatusRow, DeviceRow, HostRow };
constexpr int kKindRole = Qt::UserRole + 1;
constexpr int kKeyRole = Qt::UserRole + 2;    // device id, or saved host name
constexpr int kTypeRole = Qt::UserRole + 3;   // the remote type's name (device rows)
constexpr int kRankRole = Qt::UserRole + 4;   // place in the recency list (device rows)

enum Column { NameColumn, TypeColumn, AddressColumn, DetailsColumn };

QString foldKey(const QString &typeName)
{
    return typeName.trimmed().toCaseFolded();
}

} // namespace

RemoteBrowserDialog::RemoteBrowserDialog(HostBookmarkStore *store, QWidget *parent)
    : RemoteBrowserDialog(store, QStringList(), parent)
{
}

RemoteBrowserDialog::RemoteBrowserDialog(HostBookmarkStore *store,
                                         const QStringList &recentMachines, QWidget *parent)
    : QDialog(parent), m_store(store), m_recent(recentMachines)
{
    setWindowTitle(tr("Open Remote Log"));
    setObjectName(QStringLiteral("remoteBrowserDialog"));
    setModal(true);
    resize(760, 520);

    auto *outer = new QVBoxLayout(this);

    auto *top = new QHBoxLayout;
    m_filter = new QLineEdit(this);
    m_filter->setObjectName(QStringLiteral("remoteBrowserFilter"));
    m_filter->setPlaceholderText(tr("Filter by name, type, address or TXT record"));
    m_filter->setClearButtonEnabled(true);
    ensureReadablePlaceholder(m_filter);
    auto *filterLabel = new QLabel(tr("F&ilter:"), this);
    filterLabel->setBuddy(m_filter);
    top->addWidget(filterLabel);
    top->addWidget(m_filter, 1);
    m_rescan = new QPushButton(tr("Re&scan"), this);
    m_rescan->setObjectName(QStringLiteral("remoteBrowserRescan"));
    m_rescan->setToolTip(tr("Forget what has been found and look again"));
    top->addWidget(m_rescan);
    m_parameters = new QPushButton(tr("Remote &Parameters…"), this);
    m_parameters->setObjectName(QStringLiteral("remoteBrowserParameters"));
    top->addWidget(m_parameters);
    outer->addLayout(top);

    m_tree = new QTreeWidget(this);
    m_tree->setObjectName(QStringLiteral("remoteBrowserTree"));
    m_tree->setHeaderLabels({tr("Name"), tr("Type"), tr("Address"), tr("Details")});
    m_tree->setRootIsDecorated(true);
    m_tree->setUniformRowHeights(true);
    m_tree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_tree->header()->setStretchLastSection(true);
    m_tree->setColumnWidth(NameColumn, 220);
    m_tree->setColumnWidth(TypeColumn, 120);
    m_tree->setColumnWidth(AddressColumn, 150);
    outer->addWidget(m_tree, 1);

    auto *form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    m_log = new QComboBox(this);
    m_log->setObjectName(QStringLiteral("remoteBrowserLog"));
    m_log->setEditable(true);
    m_log->setInsertPolicy(QComboBox::NoInsert);
    m_log->lineEdit()->setPlaceholderText(QStringLiteral("/var/log/messages"));
    ensureReadablePlaceholder(m_log->lineEdit());
    auto *logLabel = new QLabel(tr("&Log file:"), this);
    logLabel->setBuddy(m_log);
    form->addRow(logLabel, m_log);

    // THE ALTERNATIVE TO DISCOVERY, beside it rather than behind a menu: a machine that
    // advertises nothing is still a machine, and typing its address is the oldest way there is.
    auto *directRow = new QHBoxLayout;
    m_direct = new QLineEdit(this);
    m_direct->setObjectName(QStringLiteral("remoteBrowserDirect"));
    m_direct->setPlaceholderText(tr("IP address, host name, or ssh:// / telnet:// address"));
    ensureReadablePlaceholder(m_direct);
    // WHICH SETTINGS THE HOST FORM STARTS FROM, chosen beside the address rather than inside the
    // form: an address on a network of cameras is almost always "one more of those", and the
    // form's own Settings from picker is a second dialog away. Created between the field and the
    // button so the tab order runs field, type, Connect. Filled by reloadDirectTypes().
    m_directType = new QComboBox(this);
    m_directType->setObjectName(QStringLiteral("remoteBrowserDirectType"));
    m_directType->setToolTip(tr("Which remote type's settings the host form starts from — "
                                "Custom to set every one yourself"));
    m_directType->setAccessibleName(tr("Settings from"));
    m_directType->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_directButton = new QPushButton(tr("&Connect…"), this);
    m_directButton->setObjectName(QStringLiteral("remoteBrowserDirectButton"));
    m_directButton->setToolTip(tr("Settle how to sign in to this address, then open the log"));
    directRow->addWidget(m_direct, 1);
    directRow->addWidget(m_directType);
    directRow->addWidget(m_directButton);
    auto *directLabel = new QLabel(tr("Or connect &directly:"), this);
    directLabel->setBuddy(m_direct);
    form->addRow(directLabel, directRow);
    outer->addLayout(form);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Open | QDialogButtonBox::Cancel, this);
    m_openButton = buttons->button(QDialogButtonBox::Open);
    outer->addWidget(buttons);

    connect(buttons, &QDialogButtonBox::accepted, this, &RemoteBrowserDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_filter, &QLineEdit::textChanged, this, &RemoteBrowserDialog::onFilterEdited);
    // Return in the filter is Return on the selected row. The key event is ignored by QLineEdit
    // and goes on to the dialog's default button as well, which is Open and is enabled exactly
    // when onActivated() accepts — and the dialog is hidden by then, so nothing is opened twice.
    connect(m_filter, &QLineEdit::returnPressed, this, [this] { onActivated(selectedRow()); });
    m_filter->installEventFilter(this);
    connect(m_rescan, &QPushButton::clicked, this, [this] {
        reloadSources();
        startBrowsing();
    });
    connect(m_parameters, &QPushButton::clicked, this, &RemoteBrowserDialog::openParameters);
    connect(m_tree, &QTreeWidget::itemSelectionChanged, this,
            &RemoteBrowserDialog::onSelectionChanged);
    // A DOUBLE-CLICK OPENS, A CLICK ONLY SELECTS — and never itemActivated, which a style may
    // emit on a single click (SH_ItemView_ActivateItemOnSingleClick: Breeze under Plasma's
    // default single-click setting). Clicking a device is how its log gets offered in the box
    // below, so a click that opened it would close the dialog before that box could be read.
    // Return is taken by hand in eventFilter(), WelcomeView's rule.
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this,
            [this](QTreeWidgetItem *item, int) { onActivated(item); });
    m_tree->installEventFilter(this);
    connect(m_log, &QComboBox::editTextChanged, this, &RemoteBrowserDialog::updateActions);
    connect(m_direct, &QLineEdit::textChanged, this, &RemoteBrowserDialog::updateActions);
    connect(m_direct, &QLineEdit::returnPressed, this, &RemoteBrowserDialog::connectDirectly);
    connect(m_directButton, &QPushButton::clicked, this, &RemoteBrowserDialog::connectDirectly);

    reloadSources();
    startBrowsing();
    updateActions();
    m_filter->setFocus();
}

RemoteBrowserDialog::~RemoteBrowserDialog()
{
    stopBrowsing();
}

void RemoteBrowserDialog::reloadSources()
{
    stopBrowsing();
    m_types = m_store ? m_store->types() : QVector<RemoteType>();
    m_hosts = m_store ? m_store->all() : QVector<HostBookmark>();
    m_tree->clear();
    m_typeGroups.clear();
    reloadDirectTypes();

    // One group per remote type, in saved order, with a status row saying what it is doing
    // until it has something to show — an empty group would read as "nothing is there".
    for (const RemoteType &t : std::as_const(m_types)) {
        auto *group = new QTreeWidgetItem(m_tree);
        group->setText(NameColumn, t.name);
        group->setText(TypeColumn, t.discovery == RemoteType::Discovery::Onvif
                                       ? tr("ONVIF")
                                       : tr("Bonjour %1").arg(t.serviceType));
        group->setData(NameColumn, kKindRole, GroupRow);
        group->setFlags(Qt::ItemIsEnabled);
        group->setFirstColumnSpanned(false);
        QFont bold = group->font(NameColumn);
        bold.setBold(true);
        group->setFont(NameColumn, bold);
        auto *status = new QTreeWidgetItem(group);
        status->setText(NameColumn, tr("Looking…"));
        status->setData(NameColumn, kKindRole, StatusRow);
        status->setFlags(Qt::NoItemFlags);
        group->setExpanded(true);
        m_typeGroups.insert(foldKey(t.name), group);
    }
    if (m_types.isEmpty()) {
        auto *none = new QTreeWidgetItem(m_tree);
        none->setText(NameColumn, tr("No remote types yet — define one in Remote Parameters to "
                                     "find devices on the network."));
        none->setData(NameColumn, kKindRole, StatusRow);
        none->setFlags(Qt::NoItemFlags);
        none->setFirstColumnSpanned(true);
    }

    m_hostsGroup = new QTreeWidgetItem(m_tree);
    m_hostsGroup->setText(NameColumn, tr("Saved hosts"));
    m_hostsGroup->setData(NameColumn, kKindRole, GroupRow);
    m_hostsGroup->setFlags(Qt::ItemIsEnabled);
    QFont bold = m_hostsGroup->font(NameColumn);
    bold.setBold(true);
    m_hostsGroup->setFont(NameColumn, bold);
    // RECENTLY OPENED FIRST, newest first, and the rest in the order they were saved. A
    // stable sort over the ranks, so "the rest" keeps that order exactly.
    QVector<HostBookmark> listed = m_hosts;
    std::stable_sort(listed.begin(), listed.end(),
                     [this](const HostBookmark &a, const HostBookmark &b) {
                         return recencyRank(a.locationFor(QString()).target())
                              < recencyRank(b.locationFor(QString()).target());
                     });
    for (const HostBookmark &h : std::as_const(listed)) {
        auto *row = new QTreeWidgetItem(m_hostsGroup);
        row->setText(NameColumn, h.displayName());
        row->setText(TypeColumn, h.connection == RemoteType::Connection::Telnet ? tr("telnet")
                                                                                : tr("SSH"));
        row->setText(AddressColumn, h.host);   // no port: see onFound()
        row->setText(DetailsColumn, h.paths.join(QStringLiteral(", ")));
        row->setData(NameColumn, kKindRole, HostRow);
        row->setData(NameColumn, kKeyRole, h.displayName());
    }
    if (m_hosts.isEmpty()) {
        auto *none = new QTreeWidgetItem(m_hostsGroup);
        none->setText(NameColumn, tr("None saved"));
        none->setData(NameColumn, kKindRole, StatusRow);
        none->setFlags(Qt::NoItemFlags);
    }
    m_hostsGroup->setExpanded(true);
    applyFilter();
}

void RemoteBrowserDialog::reloadDirectTypes()
{
    // The choice survives a reload BY NAME — Remote Parameters and the host form both reload —
    // and falls back to Custom only when the type it named has gone.
    const QString kept = m_directType->currentData().toString();
    const QSignalBlocker block(m_directType);
    m_directType->clear();
    m_directType->addItem(tr("Custom"), QString());
    for (const RemoteType &t : std::as_const(m_types))
        m_directType->addItem(t.name, t.name);
    const int at = kept.isEmpty() ? -1 : HostBookmarkStore::indexOfType(m_types, kept);
    m_directType->setCurrentIndex(at < 0 ? 0 : at + 1);
    m_directType->setEnabled(m_directType->count() > 1);
}

void RemoteBrowserDialog::startBrowsing()
{
    stopBrowsing();
    for (const RemoteType &t : std::as_const(m_types)) {
        auto browser = makeDiscoveryBrowser(t, this);
        const QString name = t.name;
        connect(browser.get(), &DiscoveryBrowser::found, this, &RemoteBrowserDialog::onFound);
        connect(browser.get(), &DiscoveryBrowser::lost, this, &RemoteBrowserDialog::onLost);
        connect(browser.get(), &DiscoveryBrowser::failed, this,
                [this, name](const QString &reason) { onFailed(name, reason); });
        browser->start(t);
        m_browsers.push_back(std::move(browser));
    }
}

void RemoteBrowserDialog::stopBrowsing()
{
    for (auto &b : m_browsers) {
        b->disconnect(this);
        b->stop();
    }
    m_browsers.clear();
}

QTreeWidgetItem *RemoteBrowserDialog::groupFor(const QString &typeName) const
{
    return m_typeGroups.value(foldKey(typeName), nullptr);
}

int RemoteBrowserDialog::recencyRank(const QString &machineKey) const
{
    const qsizetype at = m_recent.indexOf(machineKey);
    return at < 0 ? int(m_recent.size()) : int(at);
}

void RemoteBrowserDialog::onFound(const DiscoveredDevice &device)
{
    QTreeWidgetItem *group = groupFor(device.typeName);
    if (!group)
        return;
    QTreeWidgetItem *row = nullptr;
    for (int i = group->childCount() - 1; i >= 0; --i) {
        QTreeWidgetItem *child = group->child(i);
        const int kind = child->data(NameColumn, kKindRole).toInt();
        if (kind == StatusRow) {
            delete child;   // something to show now
            continue;
        }
        if (kind == DeviceRow && child->data(NameColumn, kKeyRole).toString() == device.id)
            row = child;
    }
    if (!row) {
        // RECENTLY OPENED FIRST: a device in the recency list goes in above every device of
        // this type that is later in it or not in it, and one that is not in it after every
        // device already listed — the order it would have had anyway, which is the order
        // discovery found them in. Keyed by type and id like the address it would open, so
        // a device that has moved keeps its place. A row is only ever INSERTED, never moved:
        // the rows already listed keep their order, and the selection stays on the row it
        // was on (applyFilter()'s rule).
        RemoteLocation reference;
        reference.transport = RemoteLocation::Transport::Discovered;
        reference.discoveryType = device.typeName;
        reference.host = device.id;
        const int rank = recencyRank(reference.target());
        int at = group->childCount();
        for (int i = 0; i < group->childCount(); ++i) {
            const QTreeWidgetItem *child = group->child(i);
            if (child->data(NameColumn, kKindRole).toInt() != DeviceRow
                || child->data(NameColumn, kRankRole).toInt() > rank) {
                at = i;
                break;
            }
        }
        row = new QTreeWidgetItem;
        row->setData(NameColumn, kKindRole, DeviceRow);
        row->setData(NameColumn, kKeyRole, device.id);
        row->setData(NameColumn, kTypeRole, device.typeName);
        row->setData(NameColumn, kRankRole, rank);
        group->insertChild(at, row);
    }
    row->setText(NameColumn, device.displayName);
    row->setToolTip(NameColumn, device.id);
    row->setText(TypeColumn, device.typeName);
    // THE ADDRESS ALONE, NEVER A PORT: a device's port is whatever its advertisement names —
    // for an ONVIF camera, its web service — and is the port the log is read on only where the
    // type's connection is the very service advertised (SPEC.md §3), so beside an address it
    // reads as a claim the row cannot make. A saved host's column is the address alone too,
    // one column meaning one thing.
    row->setText(AddressColumn, device.host);
    // An ONVIF camera's details are scope URIs, every standard one carrying the same long
    // prefix, so they lead with the hardware and drop it; TXT records are shown as advertised.
    const int type = HostBookmarkStore::indexOfType(m_types, device.typeName);
    const QStringList details =
        type >= 0 && m_types.at(type).discovery == RemoteType::Discovery::Onvif
            ? onvifScopesForDisplay(device.details)
            : device.details;
    row->setText(DetailsColumn, details.join(QStringLiteral("  ")));
    row->setToolTip(DetailsColumn, details.join(u'\n'));
    applyFilter();
}

void RemoteBrowserDialog::onLost(const QString &typeName, const QString &id)
{
    QTreeWidgetItem *group = groupFor(typeName);
    if (!group)
        return;
    for (int i = group->childCount() - 1; i >= 0; --i) {
        QTreeWidgetItem *child = group->child(i);
        if (child->data(NameColumn, kKindRole).toInt() == DeviceRow
            && child->data(NameColumn, kKeyRole).toString() == id) {
            delete child;
        }
    }
    applyFilter();   // settles the selection if the device that went was the selected one
}

void RemoteBrowserDialog::onFailed(const QString &typeName, const QString &reason)
{
    QTreeWidgetItem *group = groupFor(typeName);
    if (!group)
        return;
    // The status row SAYS WHY, in the backend's own words — a group that simply stays empty
    // would read as "there are no such devices", which is a claim about the network nobody made.
    for (int i = 0; i < group->childCount(); ++i) {
        QTreeWidgetItem *child = group->child(i);
        if (child->data(NameColumn, kKindRole).toInt() == StatusRow) {
            child->setText(NameColumn, reason);
            child->setToolTip(NameColumn, reason);
            child->setFirstColumnSpanned(true);
            return;
        }
    }
    auto *status = new QTreeWidgetItem(group);
    status->setText(NameColumn, reason);
    status->setToolTip(NameColumn, reason);
    status->setData(NameColumn, kKindRole, StatusRow);
    status->setFlags(Qt::NoItemFlags);
    status->setFirstColumnSpanned(true);
}

QList<QTreeWidgetItem *> RemoteBrowserDialog::visibleResults() const
{
    QList<QTreeWidgetItem *> out;
    for (int g = 0; g < m_tree->topLevelItemCount(); ++g) {
        QTreeWidgetItem *group = m_tree->topLevelItem(g);
        if (group->isHidden())
            continue;
        for (int i = 0; i < group->childCount(); ++i) {
            QTreeWidgetItem *child = group->child(i);
            const int kind = child->data(NameColumn, kKindRole).toInt();
            if (!child->isHidden() && (kind == DeviceRow || kind == HostRow))
                out.append(child);
        }
    }
    return out;
}

void RemoteBrowserDialog::selectRow(QTreeWidgetItem *row)
{
    if (!row) {
        m_tree->clearSelection();
        return;
    }
    // setCurrentItem() selects without taking the focus, which is what lets the filter keep
    // it. scrollToItem() opens a group the reader collapsed rather than leaving Return to open
    // a row nobody can see — and it is called even though the view scrolls to a new current
    // row by itself, because a selection that does not move (Down at the last result) is no
    // new current row.
    m_tree->setCurrentItem(row);
    m_tree->scrollToItem(row);
}

void RemoteBrowserDialog::stepSelection(int step)
{
    // Over the RESULTS, not the tree's rows: a group heading and a status line are never
    // chosen, so an arrow that landed on one would leave nothing selected and Open disabled.
    // No wrap at either end, as in any list; from no selection, Down starts at the top and Up
    // at the bottom.
    const QList<QTreeWidgetItem *> results = visibleResults();
    if (results.isEmpty())
        return;
    const qsizetype at = results.indexOf(selectedRow());
    const qsizetype next = at < 0 ? (step > 0 ? 0 : results.size() - 1)
                                  : qBound(qsizetype(0), at + step, results.size() - 1);
    selectRow(results.at(next));
}

bool RemoteBrowserDialog::eventFilter(QObject *watched, QEvent *event)
{
    // UP AND DOWN IN THE FILTER MOVE THE SELECTION, and the focus stays where the typing is.
    // Only the press is taken: QLineEdit does nothing with an arrow's release, and an
    // auto-repeated press is one more step, which is what holding the key should do.
    if (watched == m_filter && event->type() == QEvent::KeyPress) {
        const auto *key = static_cast<QKeyEvent *>(event);
        const Qt::KeyboardModifiers mods = key->modifiers() & ~Qt::KeypadModifier;
        if (mods == Qt::NoModifier && (key->key() == Qt::Key_Down || key->key() == Qt::Key_Up)) {
            stepSelection(key->key() == Qt::Key_Down ? 1 : -1);
            return true;
        }
    }
    // RETURN ON THE LIST opens the selected row: see the comment over the itemDoubleClicked
    // connection. Only the press is taken, and only over a selected row, so Return elsewhere
    // still reaches the dialog's default button.
    if (watched == m_tree && event->type() == QEvent::KeyPress) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        if (key == Qt::Key_Return || key == Qt::Key_Enter) {
            if (QTreeWidgetItem *item = m_tree->currentItem(); item && item->isSelected()) {
                onActivated(item);
                return true;
            }
        }
    }
    return QDialog::eventFilter(watched, event);
}

QTreeWidgetItem *RemoteBrowserDialog::selectedRow() const
{
    const auto items = m_tree->selectedItems();
    if (items.isEmpty())
        return nullptr;
    QTreeWidgetItem *item = items.first();
    const int kind = item->data(NameColumn, kKindRole).toInt();
    return kind == DeviceRow || kind == HostRow ? item : nullptr;
}

void RemoteBrowserDialog::onSelectionChanged()
{
    // THE LOG FIELD FOLLOWS THE SELECTION: a device of a type offers the type's default log,
    // a saved host every log remembered on it. What was typed is replaced only by something
    // to replace it with, so a path typed before choosing a row with nothing to offer stays.
    // An OFFER is not something typed, though, and goes with the row that offered it: the
    // filter selects a result per keystroke, so a row passed through on the way to a host
    // with no remembered log would otherwise hand that host a log path from somewhere else.
    QTreeWidgetItem *row = selectedRow();
    if (!row) {
        updateActions();
        return;
    }
    QStringList offers;
    if (row->data(NameColumn, kKindRole).toInt() == DeviceRow) {
        const int at = HostBookmarkStore::indexOfType(m_types,
                                                      row->data(NameColumn, kTypeRole).toString());
        if (at >= 0 && !m_types.at(at).defaultLogPath.isEmpty())
            offers.append(m_types.at(at).defaultLogPath);
    } else {
        const int at = HostBookmarkStore::indexOfName(m_hosts,
                                                      row->data(NameColumn, kKeyRole).toString());
        if (at >= 0)
            offers = m_hosts.at(at).paths;
    }
    const QSignalBlocker block(m_log);
    if (!offers.isEmpty()) {
        m_log->clear();
        m_log->addItems(offers);
        m_log->setEditText(offers.first());
    } else if (m_log->findText(m_log->currentText()) >= 0) {
        // The field holds one of its own items, and its items are only ever offers — it
        // inserts nothing typed (NoInsert) — so this is the last row's offer, unedited.
        m_log->clear();
        m_log->clearEditText();
    }
    updateActions();
}

void RemoteBrowserDialog::onActivated(QTreeWidgetItem *item)
{
    const int kind = item ? item->data(NameColumn, kKindRole).toInt() : 0;
    if (kind != DeviceRow && kind != HostRow)
        return;
    m_tree->setCurrentItem(item);
    if (m_log->currentText().trimmed().isEmpty()) {
        // Nothing to open yet: say where the missing half goes rather than doing nothing.
        m_log->setFocus();
        return;
    }
    accept();
}

void RemoteBrowserDialog::onFilterEdited()
{
    applyFilter();
    // EVERY EDIT SELECTS THE FIRST RESULT, an emptied field included, so Return opens the
    // best match of what was just typed — even over a row picked with the arrows a moment
    // ago, the typing being the newer word on what is wanted.
    const QList<QTreeWidgetItem *> results = visibleResults();
    selectRow(results.isEmpty() ? nullptr : results.first());
}

void RemoteBrowserDialog::applyFilter()
{
    const QString needle = m_filter->text().trimmed();
    const auto matches = [&needle](const QTreeWidgetItem *item) {
        if (needle.isEmpty())
            return true;
        for (int c = 0; c < 4; ++c) {
            if (item->text(c).contains(needle, Qt::CaseInsensitive))
                return true;
        }
        return item->data(NameColumn, kKeyRole).toString().contains(needle, Qt::CaseInsensitive);
    };
    for (int g = 0; g < m_tree->topLevelItemCount(); ++g) {
        QTreeWidgetItem *group = m_tree->topLevelItem(g);
        // A filter that matches the GROUP (a type's name) shows the whole group.
        const bool groupMatches = !needle.isEmpty() && matches(group);
        int visible = 0;
        for (int i = 0; i < group->childCount(); ++i) {
            QTreeWidgetItem *child = group->child(i);
            const int kind = child->data(NameColumn, kKindRole).toInt();
            const bool show = kind == StatusRow ? needle.isEmpty() : (groupMatches || matches(child));
            child->setHidden(!show);
            if (show)
                ++visible;
        }
        group->setHidden(!needle.isEmpty() && visible == 0 && !groupMatches);
    }
    // A selection the filter just hid is not something Open should act on.
    QTreeWidgetItem *row = selectedRow();
    if (row && row->isHidden()) {
        m_tree->clearSelection();
        row = nullptr;
    }
    // WHILE SOMETHING IS TYPED A RESULT IS SELECTED IF THERE IS ONE, so a device that turns up
    // to match it is ready for Return as it would have been had it been there first. Only a
    // selection that is MISSING is filled in: a device arriving above the one selected does not
    // take the selection from under the reader. With nothing typed, nothing is chosen for them.
    if (!row && !needle.isEmpty()) {
        const QList<QTreeWidgetItem *> results = visibleResults();
        if (!results.isEmpty())
            selectRow(results.first());
    }
    updateActions();
}

void RemoteBrowserDialog::updateActions()
{
    m_openButton->setEnabled(selectedRow() && !m_log->currentText().trimmed().isEmpty());
    m_directButton->setEnabled(!m_direct->text().trimmed().isEmpty());
}

void RemoteBrowserDialog::connectDirectly()
{
    const QString address = m_direct->text().trimmed();
    if (address.isEmpty())
        return;
    // THE HOST FORM SETTLES THE REST — connection, account, port, the console preset — and
    // its "Settings from" picker is how a type or another saved host fills it in, so an
    // address typed here need not have every setting typed as well.
    OpenRemoteDialog form(m_store, this);
    // TYPE FIRST, ADDRESS SECOND: a scheme, account or port spelled in the address and a log
    // typed above both say more than the type's defaults do, so they are written over it.
    if (const QString typeName = m_directType->currentData().toString(); !typeName.isEmpty())
        form.presetSettingsFrom(typeName);
    form.presetAddress(address, m_log->currentText().trimmed());
    if (form.exec() != QDialog::Accepted || form.chosenUrl().isEmpty()) {
        reloadSources();   // the form may have saved or removed a host
        startBrowsing();
        return;
    }
    m_choice = Choice::Direct;
    m_chosenUrl = form.chosenUrl();
    m_chosenConsolePreset = form.chosenConsolePreset();
    QDialog::accept();
}

void RemoteBrowserDialog::openParameters()
{
    RemoteParametersDialog parameters(m_store, this);
    parameters.exec();
    reloadSources();
    startBrowsing();
}

void RemoteBrowserDialog::accept()
{
    QTreeWidgetItem *row = selectedRow();
    const QString path = m_log->currentText().trimmed();
    if (!row || path.isEmpty())
        return;   // a guard only: Open is disabled while this can happen

    if (row->data(NameColumn, kKindRole).toInt() == DeviceRow) {
        // BY REFERENCE: the type and the device's own id, never the address it was found at.
        RemoteLocation location;
        location.transport = RemoteLocation::Transport::Discovered;
        location.discoveryType = row->data(NameColumn, kTypeRole).toString();
        location.host = row->data(NameColumn, kKeyRole).toString();
        location.path = path.startsWith(u'/') || path.startsWith(u'~') ? path : u'/' + path;
        m_choice = Choice::Discovered;
        m_chosenUrl = location.toString();
    } else {
        m_choice = Choice::SavedHost;
        m_chosenHost = row->data(NameColumn, kKeyRole).toString();
        m_chosenPath = path;
    }
    QDialog::accept();
}

} // namespace loftail
