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

// File ▸ Open Remote, the browser (SPEC.md §3): discovered devices under their types, saved
// hosts beside them, a filter over both, and an address typed outright — and what each of those
// hands back. A scripted DiscoveryBrowser stands in for the network through the factory seam,
// so every case here is about the dialog and none about a responder.

#include <QtTest>

#include <QApplication>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QLineEdit>
#include <QProxyStyle>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTimer>
#include <QTreeWidget>

#include "DiscoveryBrowser.h"
#include "FakeSecretStore.h"
#include "HostBookmarkStore.h"
#include "OpenRemoteDialog.h"
#include "RemoteBrowserDialog.h"
#include "RemoteLocation.h"
#include "SecretStore.h"
#include "SshPrompter.h"

using namespace loftail;

namespace {

// What the network holds, per type name: devices to report, or a reason the browse fails.
struct Script
{
    QHash<QString, QList<DiscoveredDevice>> devices;
    QHash<QString, QString> failures;
};

class ScriptedBrowser final : public DiscoveryBrowser
{
public:
    ScriptedBrowser(const Script *script, QObject *parent)
        : DiscoveryBrowser(parent), m_script(script)
    {
    }
    void start(const RemoteType &type) override
    {
        m_type = type;
        QTimer::singleShot(10, this, [this] {
            if (m_script->failures.contains(m_type.name)) {
                emit failed(m_script->failures.value(m_type.name));
                return;
            }
            for (const DiscoveredDevice &d : m_script->devices.value(m_type.name))
                report(m_type, d);
        });
    }
    void stop() override {}
    void loseIt(const QString &id) { emit lost(m_type.name, id); }

private:
    const Script *m_script;
    RemoteType m_type;
};

DiscoveredDevice device(const QString &id, const QString &name, const QString &host,
                        const QStringList &txt)
{
    DiscoveredDevice d;
    d.id = id;
    d.displayName = name;
    d.host = host;
    d.port = 22;
    d.details = txt;
    return d;
}

QList<QTreeWidgetItem *> rowsUnder(QTreeWidget *tree, const QString &group)
{
    QList<QTreeWidgetItem *> out;
    for (int g = 0; g < tree->topLevelItemCount(); ++g) {
        QTreeWidgetItem *top = tree->topLevelItem(g);
        if (top->text(0) != group)
            continue;
        for (int i = 0; i < top->childCount(); ++i) {
            if (top->child(i)->flags() & Qt::ItemIsSelectable)
                out.append(top->child(i));
        }
    }
    return out;
}

QTreeWidgetItem *rowNamed(QTreeWidget *tree, const QString &group, const QString &name)
{
    for (QTreeWidgetItem *row : rowsUnder(tree, group)) {
        if (row->text(0) == name)
            return row;
    }
    return nullptr;
}

} // namespace

class TestRemoteBrowser : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dir;
    Script        m_script;
    FakeSecretStore m_secrets;

    HostBookmarkStore freshStore()
    {
        const QString sub = m_dir.filePath(QString::number(++m_serial));
        QDir().mkpath(sub);
        return HostBookmarkStore(sub);
    }
    int m_serial = 0;

    static RemoteType cameras()
    {
        RemoteType t;
        t.name = QStringLiteral("Cameras");
        t.serviceType = QStringLiteral("_ssh._tcp");
        t.txtRe = QStringLiteral("^model=X");
        t.connection = RemoteType::Connection::Telnet;
        t.user = QStringLiteral("root");
        t.defaultLogPath = QStringLiteral("/var/log/camera.log");
        return t;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        QStandardPaths::setTestModeEnabled(true);
        setSecretStore(&m_secrets);
        setDiscoveryBrowserFactory([this](const RemoteType &, QObject *parent) {
            return std::make_unique<ScriptedBrowser>(&m_script, parent);
        });
    }
    void cleanupTestCase()
    {
        setDiscoveryBrowserFactory(nullptr);
        setSecretStore(nullptr);
    }
    void init()
    {
        m_script = Script{};
        clearDiscoveredDevices();
        SshCredentialCache::clear();
    }

    void discoveredDevicesAppearUnderTheirTypeAndOpenByReference();
    void aDeviceTheTypeExcludesIsNotListed();
    void aLostDeviceLeavesTheList();
    void theFilterNarrowsEveryGroupAtOnce();
    void aSavedHostIsChosenByNameWithItsRememberedLogs();
    void aTypeThatCannotBrowseSaysWhyInItsGroup();
    void connectingDirectlyFillsTheHostFormFromAType();
    void theDirectRowOffersEveryTypeAndCustom();
    void aTypeChosenBesideTheAddressFillsTheHostFormBeforeItOpens();
    void aLogTypedInTheBrowserWinsOverTheTypesDefault();
    void openWaitsForARowAndALog();
    void aSingleClickSelectsAndDoesNotOpenEvenWhereTheStyleActivatesOnOneClick();
};

void TestRemoteBrowser::discoveredDevicesAppearUnderTheirTypeAndOpenByReference()
{
    HostBookmarkStore store = freshStore();
    QVERIFY(store.saveType(cameras()));
    m_script.devices[QStringLiteral("Cameras")] = {
        device(QStringLiteral("urn:uuid:cam-1"), QStringLiteral("Lobby"),
               QStringLiteral("10.0.0.5"), {QStringLiteral("model=X100")})};

    RemoteBrowserDialog dialog(&store);
    auto *tree = dialog.findChild<QTreeWidget *>(QStringLiteral("remoteBrowserTree"));
    auto *log = dialog.findChild<QComboBox *>(QStringLiteral("remoteBrowserLog"));
    QVERIFY(tree && log);
    QTRY_VERIFY(rowNamed(tree, QStringLiteral("Cameras"), QStringLiteral("Lobby")));
    QTreeWidgetItem *lobby = rowNamed(tree, QStringLiteral("Cameras"), QStringLiteral("Lobby"));
    QCOMPARE(lobby->text(2), QStringLiteral("10.0.0.5:22"));

    tree->setCurrentItem(lobby);
    // The type's default log is offered as soon as the device is chosen.
    QCOMPARE(log->currentText(), QStringLiteral("/var/log/camera.log"));

    // RETURN ON THE ROW opens it — taken by hand in the dialog's event filter.
    dialog.show();
    tree->setFocus();
    QTest::keyClick(tree, Qt::Key_Return);
    QTRY_COMPARE(dialog.result(), int(QDialog::Accepted));
    QCOMPARE(dialog.choice(), RemoteBrowserDialog::Choice::Discovered);
    // BY REFERENCE: the type and the device's own id, and no address anywhere in it.
    const auto opened = RemoteLocation::parse(dialog.chosenUrl());
    QVERIFY(opened.has_value());
    QCOMPARE(opened->transport, RemoteLocation::Transport::Discovered);
    QCOMPARE(opened->discoveryType, QStringLiteral("Cameras"));
    QCOMPARE(opened->host, QStringLiteral("urn:uuid:cam-1"));
    QCOMPARE(opened->path, QStringLiteral("/var/log/camera.log"));
    QVERIFY(!dialog.chosenUrl().contains(QStringLiteral("10.0.0.5")));
}

void TestRemoteBrowser::aDeviceTheTypeExcludesIsNotListed()
{
    HostBookmarkStore store = freshStore();
    QVERIFY(store.saveType(cameras()));
    m_script.devices[QStringLiteral("Cameras")] = {
        device(QStringLiteral("cam"), QStringLiteral("Camera"), QStringLiteral("10.0.0.5"),
               {QStringLiteral("model=X1")}),
        device(QStringLiteral("printer"), QStringLiteral("Printer"), QStringLiteral("10.0.0.6"),
               {QStringLiteral("model=LaserJet")})};
    RemoteBrowserDialog dialog(&store);
    auto *tree = dialog.findChild<QTreeWidget *>(QStringLiteral("remoteBrowserTree"));
    QTRY_VERIFY(rowNamed(tree, QStringLiteral("Cameras"), QStringLiteral("Camera")));
    QTest::qWait(100);
    QVERIFY(!rowNamed(tree, QStringLiteral("Cameras"), QStringLiteral("Printer")));
}

void TestRemoteBrowser::aLostDeviceLeavesTheList()
{
    HostBookmarkStore store = freshStore();
    QVERIFY(store.saveType(cameras()));
    m_script.devices[QStringLiteral("Cameras")] = {
        device(QStringLiteral("cam"), QStringLiteral("Camera"), QStringLiteral("10.0.0.5"),
               {QStringLiteral("model=X1")})};
    RemoteBrowserDialog dialog(&store);
    auto *tree = dialog.findChild<QTreeWidget *>(QStringLiteral("remoteBrowserTree"));
    QTRY_VERIFY(rowNamed(tree, QStringLiteral("Cameras"), QStringLiteral("Camera")));
    auto browsers = dialog.findChildren<DiscoveryBrowser *>();
    QVERIFY(!browsers.isEmpty());
    static_cast<ScriptedBrowser *>(browsers.first())->loseIt(QStringLiteral("cam"));
    QVERIFY(!rowNamed(tree, QStringLiteral("Cameras"), QStringLiteral("Camera")));
}

void TestRemoteBrowser::theFilterNarrowsEveryGroupAtOnce()
{
    HostBookmarkStore store = freshStore();
    QVERIFY(store.saveType(cameras()));
    HostBookmark h;
    h.label = QStringLiteral("build server");
    h.host = QStringLiteral("10.1.1.1");
    h.paths = {QStringLiteral("/var/log/ci.log")};
    QVERIFY(store.save(h));
    m_script.devices[QStringLiteral("Cameras")] = {
        device(QStringLiteral("a"), QStringLiteral("Lobby"), QStringLiteral("10.0.0.5"),
               {QStringLiteral("model=X1")}),
        device(QStringLiteral("b"), QStringLiteral("Garage"), QStringLiteral("10.0.0.6"),
               {QStringLiteral("model=X2"), QStringLiteral("room=lobby")})};
    RemoteBrowserDialog dialog(&store);
    auto *tree = dialog.findChild<QTreeWidget *>(QStringLiteral("remoteBrowserTree"));
    auto *filter = dialog.findChild<QLineEdit *>(QStringLiteral("remoteBrowserFilter"));
    QTRY_COMPARE(rowsUnder(tree, QStringLiteral("Cameras")).size(), 2);

    // "lobby" is one device's name and the other's TXT record — both stay; the saved host goes.
    filter->setText(QStringLiteral("LOBBY"));
    QVERIFY(!rowNamed(tree, QStringLiteral("Cameras"), QStringLiteral("Lobby"))->isHidden());
    QVERIFY(!rowNamed(tree, QStringLiteral("Cameras"), QStringLiteral("Garage"))->isHidden());
    QVERIFY(rowNamed(tree, QStringLiteral("Saved hosts"), QStringLiteral("build server"))
                ->parent()->isHidden());

    filter->setText(QStringLiteral("10.1.1"));
    QVERIFY(rowNamed(tree, QStringLiteral("Cameras"), QStringLiteral("Lobby"))->isHidden());
    QVERIFY(!rowNamed(tree, QStringLiteral("Saved hosts"), QStringLiteral("build server"))
                 ->isHidden());

    filter->clear();
    QVERIFY(!rowNamed(tree, QStringLiteral("Cameras"), QStringLiteral("Garage"))->isHidden());
}

void TestRemoteBrowser::aSavedHostIsChosenByNameWithItsRememberedLogs()
{
    HostBookmarkStore store = freshStore();
    HostBookmark h;
    h.label = QStringLiteral("prod");
    h.host = QStringLiteral("web1");
    h.paths = {QStringLiteral("/var/log/app.log"), QStringLiteral("/var/log/sys.log")};
    QVERIFY(store.save(h));
    RemoteBrowserDialog dialog(&store);
    auto *tree = dialog.findChild<QTreeWidget *>(QStringLiteral("remoteBrowserTree"));
    auto *log = dialog.findChild<QComboBox *>(QStringLiteral("remoteBrowserLog"));
    QTreeWidgetItem *row = rowNamed(tree, QStringLiteral("Saved hosts"), QStringLiteral("prod"));
    QVERIFY(row);
    tree->setCurrentItem(row);
    QCOMPARE(log->count(), 2);
    log->setCurrentIndex(1);
    dialog.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Open)->click();
    QCOMPARE(dialog.result(), int(QDialog::Accepted));
    QCOMPARE(dialog.choice(), RemoteBrowserDialog::Choice::SavedHost);
    // By NAME, so MainWindow::openRemoteBookmark() applies the host's own settings.
    QCOMPARE(dialog.chosenHost(), QStringLiteral("prod"));
    QCOMPARE(dialog.chosenPath(), QStringLiteral("/var/log/sys.log"));
}

void TestRemoteBrowser::aTypeThatCannotBrowseSaysWhyInItsGroup()
{
    HostBookmarkStore store = freshStore();
    QVERIFY(store.saveType(cameras()));
    m_script.failures[QStringLiteral("Cameras")] =
        QStringLiteral("The Avahi daemon is not running");
    RemoteBrowserDialog dialog(&store);
    auto *tree = dialog.findChild<QTreeWidget *>(QStringLiteral("remoteBrowserTree"));
    QTRY_VERIFY([&] {
        for (int g = 0; g < tree->topLevelItemCount(); ++g) {
            QTreeWidgetItem *top = tree->topLevelItem(g);
            for (int i = 0; i < top->childCount(); ++i) {
                if (top->child(i)->text(0).contains(QStringLiteral("Avahi daemon")))
                    return true;
            }
        }
        return false;
    }());
}

void TestRemoteBrowser::connectingDirectlyFillsTheHostFormFromAType()
{
    // The requirement's alternative to discovery: an IP typed outright, the host form opened to
    // settle the rest, and an existing remote type CHOSEN rather than every setting typed.
    HostBookmarkStore store = freshStore();
    QVERIFY(store.saveType(cameras()));
    RemoteBrowserDialog dialog(&store);
    auto *direct = dialog.findChild<QLineEdit *>(QStringLiteral("remoteBrowserDirect"));
    auto *connectButton = dialog.findChild<QPushButton *>(QStringLiteral("remoteBrowserDirectButton"));
    QVERIFY(direct && connectButton);
    QVERIFY(!connectButton->isEnabled());
    direct->setText(QStringLiteral("10.0.0.9"));
    QVERIFY(connectButton->isEnabled());

    bool sawForm = false;
    QTimer::singleShot(0, this, [&] {
        auto *form = qobject_cast<OpenRemoteDialog *>(QApplication::activeModalWidget());
        QVERIFY(form);
        sawForm = true;
        auto *host = form->findChild<QLineEdit *>(QStringLiteral("remoteHostField"));
        QCOMPARE(host->text(), QStringLiteral("10.0.0.9"));
        auto *from = form->findChild<QComboBox *>(QStringLiteral("remoteSettingsFrom"));
        // CUSTOM beside the address leaves the form where it always started.
        QCOMPARE(from->currentIndex(), 0);
        const int at = from->findData(QStringLiteral("type:Cameras"));
        QVERIFY(at > 0);
        from->setCurrentIndex(at);
        emit from->activated(at);
        // The type's connection, account and default log came across; the host typed stayed.
        QCOMPARE(form->findChild<QComboBox *>(QStringLiteral("remoteConnectionCombo"))
                     ->currentData().toInt(),
                 int(RemoteType::Connection::Telnet));
        QCOMPARE(form->findChild<QLineEdit *>(QStringLiteral("remoteUserField"))->text(),
                 QStringLiteral("root"));
        QCOMPARE(host->text(), QStringLiteral("10.0.0.9"));
        form->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Open)->click();
    });
    connectButton->click();
    QVERIFY(sawForm);
    QCOMPARE(dialog.result(), int(QDialog::Accepted));
    QCOMPARE(dialog.choice(), RemoteBrowserDialog::Choice::Direct);
    QCOMPARE(dialog.chosenUrl(), QStringLiteral("telnet://root@10.0.0.9:23/var/log/camera.log"));
}

void TestRemoteBrowser::theDirectRowOffersEveryTypeAndCustom()
{
    HostBookmarkStore store = freshStore();
    RemoteBrowserDialog dialog(&store);
    auto *picker = dialog.findChild<QComboBox *>(QStringLiteral("remoteBrowserDirectType"));
    auto *rescan = dialog.findChild<QPushButton *>(QStringLiteral("remoteBrowserRescan"));
    QVERIFY(picker && rescan);
    // With no type saved there is nothing to choose: Custom alone, and the picker greyed.
    QCOMPARE(picker->count(), 1);
    QVERIFY(picker->itemData(0).toString().isEmpty());
    QVERIFY(!picker->isEnabled());

    QVERIFY(store.saveType(cameras()));
    RemoteType routers;
    routers.name = QStringLiteral("Routers");
    routers.serviceType = QStringLiteral("_ssh._tcp");
    QVERIFY(store.saveType(routers));
    rescan->click();
    QCOMPARE(picker->count(), 3);
    QVERIFY(picker->isEnabled());
    QVERIFY(picker->itemData(0).toString().isEmpty());   // Custom stays first
    QCOMPARE(picker->itemData(1).toString(), QStringLiteral("Cameras"));
    QCOMPARE(picker->itemData(2).toString(), QStringLiteral("Routers"));

    // A choice survives a reload by name, and falls back to Custom once its type is gone.
    picker->setCurrentIndex(2);
    rescan->click();
    QCOMPARE(picker->currentData().toString(), QStringLiteral("Routers"));
    QVERIFY(store.removeType(QStringLiteral("Routers")));
    rescan->click();
    QCOMPARE(picker->currentIndex(), 0);
}

void TestRemoteBrowser::aTypeChosenBesideTheAddressFillsTheHostFormBeforeItOpens()
{
    HostBookmarkStore store = freshStore();
    QVERIFY(store.saveType(cameras()));
    RemoteBrowserDialog dialog(&store);
    auto *direct = dialog.findChild<QLineEdit *>(QStringLiteral("remoteBrowserDirect"));
    auto *picker = dialog.findChild<QComboBox *>(QStringLiteral("remoteBrowserDirectType"));
    auto *connectButton = dialog.findChild<QPushButton *>(QStringLiteral("remoteBrowserDirectButton"));
    QVERIFY(direct && picker && connectButton);
    picker->setCurrentIndex(picker->findData(QStringLiteral("Cameras")));
    direct->setText(QStringLiteral("10.0.0.9"));

    // What the form showed is RECORDED in the lambda and asserted after it, and the form is
    // closed unconditionally: a QCOMPARE failing inside the lambda would return out of it and
    // leave the modal up, which hangs the case instead of failing it.
    bool sawForm = false;
    QString from, user, host;
    int connection = -1;
    QTimer::singleShot(0, this, [&] {
        auto *form = qobject_cast<OpenRemoteDialog *>(QApplication::activeModalWidget());
        if (!form)
            return;
        sawForm = true;
        from = form->findChild<QComboBox *>(QStringLiteral("remoteSettingsFrom"))
                   ->currentData().toString();
        connection = form->findChild<QComboBox *>(QStringLiteral("remoteConnectionCombo"))
                         ->currentData().toInt();
        user = form->findChild<QLineEdit *>(QStringLiteral("remoteUserField"))->text();
        host = form->findChild<QLineEdit *>(QStringLiteral("remoteHostField"))->text();
        form->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Open)->click();
        if (form->isVisible())
            form->reject();   // Open was disabled: no log path came across
    });
    connectButton->click();
    QVERIFY(sawForm);
    // ALREADY FILLED, with no gesture inside the form — and the form says where from.
    QCOMPARE(from, QStringLiteral("type:Cameras"));
    QCOMPARE(connection, int(RemoteType::Connection::Telnet));
    QCOMPARE(user, QStringLiteral("root"));
    QCOMPARE(host, QStringLiteral("10.0.0.9"));
    QCOMPARE(dialog.result(), int(QDialog::Accepted));
    QCOMPARE(dialog.choice(), RemoteBrowserDialog::Choice::Direct);
    QCOMPARE(dialog.chosenUrl(), QStringLiteral("telnet://root@10.0.0.9:23/var/log/camera.log"));
}

void TestRemoteBrowser::aLogTypedInTheBrowserWinsOverTheTypesDefault()
{
    HostBookmarkStore store = freshStore();
    QVERIFY(store.saveType(cameras()));
    RemoteBrowserDialog dialog(&store);
    auto *direct = dialog.findChild<QLineEdit *>(QStringLiteral("remoteBrowserDirect"));
    auto *picker = dialog.findChild<QComboBox *>(QStringLiteral("remoteBrowserDirectType"));
    auto *log = dialog.findChild<QComboBox *>(QStringLiteral("remoteBrowserLog"));
    auto *connectButton = dialog.findChild<QPushButton *>(QStringLiteral("remoteBrowserDirectButton"));
    QVERIFY(direct && picker && log && connectButton);
    picker->setCurrentIndex(picker->findData(QStringLiteral("Cameras")));
    log->setEditText(QStringLiteral("/var/log/other.log"));
    direct->setText(QStringLiteral("10.0.0.9"));

    QTimer::singleShot(0, this, [] {
        if (auto *form = qobject_cast<OpenRemoteDialog *>(QApplication::activeModalWidget())) {
            form->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Open)->click();
            if (form->isVisible())
                form->reject();
        }
    });
    connectButton->click();
    QCOMPARE(dialog.result(), int(QDialog::Accepted));
    QCOMPARE(dialog.chosenUrl(), QStringLiteral("telnet://root@10.0.0.9:23/var/log/other.log"));
}

void TestRemoteBrowser::openWaitsForARowAndALog()
{
    HostBookmarkStore store = freshStore();
    HostBookmark h;
    h.label = QStringLiteral("nologs");
    h.host = QStringLiteral("web2");
    QVERIFY(store.save(h));
    RemoteBrowserDialog dialog(&store);
    auto *open = dialog.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Open);
    auto *tree = dialog.findChild<QTreeWidget *>(QStringLiteral("remoteBrowserTree"));
    auto *log = dialog.findChild<QComboBox *>(QStringLiteral("remoteBrowserLog"));
    QVERIFY(!open->isEnabled());
    tree->setCurrentItem(rowNamed(tree, QStringLiteral("Saved hosts"), QStringLiteral("nologs")));
    QVERIFY2(!open->isEnabled(), "a host with no log is not something to open yet");
    log->setEditText(QStringLiteral("/var/log/a.log"));
    QVERIFY(open->isEnabled());
}

namespace {
// Breeze under Plasma's default "single-click to open": the hint that makes QAbstractItemView
// emit itemActivated on a single click. CI resolves Fusion, which leaves it off, so without
// this the case passes against the very connection it exists to forbid.
class SingleClickStyle : public QProxyStyle
{
public:
    int styleHint(StyleHint hint, const QStyleOption *option, const QWidget *widget,
                  QStyleHintReturn *returnData) const override
    {
        if (hint == SH_ItemView_ActivateItemOnSingleClick)
            return 1;
        return QProxyStyle::styleHint(hint, option, widget, returnData);
    }
};
} // namespace

void TestRemoteBrowser::aSingleClickSelectsAndDoesNotOpenEvenWhereTheStyleActivatesOnOneClick()
{
    HostBookmarkStore store = freshStore();
    QVERIFY(store.saveType(cameras()));
    m_script.devices[QStringLiteral("Cameras")] = {
        device(QStringLiteral("urn:uuid:cam-1"), QStringLiteral("Lobby"),
               QStringLiteral("10.0.0.5"), {QStringLiteral("model=X100")})};

    RemoteBrowserDialog dialog(&store);
    auto *tree = dialog.findChild<QTreeWidget *>(QStringLiteral("remoteBrowserTree"));
    auto *log = dialog.findChild<QComboBox *>(QStringLiteral("remoteBrowserLog"));
    QVERIFY(tree && log);
    SingleClickStyle style;
    tree->setStyle(&style);
    dialog.show();
    QVERIFY(QTest::qWaitForWindowExposed(&dialog));
    QTRY_VERIFY(rowNamed(tree, QStringLiteral("Cameras"), QStringLiteral("Lobby")));
    QTreeWidgetItem *lobby = rowNamed(tree, QStringLiteral("Cameras"), QStringLiteral("Lobby"));
    QVERIFY(style.styleHint(QStyle::SH_ItemView_ActivateItemOnSingleClick, nullptr, tree, nullptr));

    const QPoint at = tree->visualItemRect(lobby).center();
    QTest::mouseClick(tree->viewport(), Qt::LeftButton, {}, at);
    QTest::qWait(100);
    QVERIFY2(dialog.isVisible() && dialog.result() != int(QDialog::Accepted),
             "a single click opened the row; it must only select it");
    QCOMPARE(tree->currentItem(), lobby);
    // The click is what offers the log, and the reader needs the dialog still up to see it.
    QCOMPARE(log->currentText(), QStringLiteral("/var/log/camera.log"));

    QTest::mouseDClick(tree->viewport(), Qt::LeftButton, {}, at);
    QTRY_COMPARE(dialog.result(), int(QDialog::Accepted));
    QCOMPARE(dialog.choice(), RemoteBrowserDialog::Choice::Discovered);
    tree->setStyle(nullptr);
}

int main(int argc, char *argv[])
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    TestRemoteBrowser test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_remotebrowser.moc"
