// DJ Mantra for Mac: asks to update at start (MANTRA_MANIFEST modules/update-at-start.md).
// Copyright (C) 2026 Marko Bosko. Part of DJ Mantra, a modified version of Mixxx.
// License: GPL-2.0-or-later (see COPYING and LICENSE).
#include "djmantra/updater.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QPushButton>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QtDebug>

#include "moc_updater.cpp"

namespace djmantra {

namespace {

// Waits for DJ Mantra to quit, opens the dmg, signs the new copy "Mantra Apps" (ad hoc when that
// identity is missing), swaps it in at the same path and opens it. Any failure: the old copy stays.
const char* kSwapScript = R"(#!/bin/bash
P="$1"; T="$2"; D="$3"
while kill -0 "$P" 2>/dev/null; do sleep 0.3; done
W=$(mktemp -d "${TMPDIR:-/tmp}/djmantra-update.XXXXXX") || { open "$T"; exit 1; }
mkdir -p "$W/mnt"
yes | hdiutil attach -nobrowse -noautoopen -mountpoint "$W/mnt" "$D" >/dev/null || { open "$T"; exit 1; }
S=$(ls -d "$W/mnt"/*.app | head -1)
N="$W/new.app"
ditto "$S" "$N"; hdiutil detach -quiet "$W/mnt"
[ -d "$N" ] || { open "$T"; exit 1; }
xattr -dr com.apple.quarantine "$N" 2>/dev/null
codesign --force --deep -s "Mantra Apps" "$N" 2>/dev/null || codesign --force --deep -s - "$N"
rm -rf "$T.old"; mv "$T" "$T.old" || { open "$T"; exit 1; }
if ditto "$N" "$T"; then rm -rf "$T.old"; else rm -rf "$T"; mv "$T.old" "$T"; fi
rm -rf "$W"
open "$T"
)";

int versionFromTag(const QString& tag) {
    QString t = tag.trimmed();
    if (t.startsWith(QLatin1Char('v')) || t.startsWith(QLatin1Char('V'))) {
        t = t.mid(1);
    }
    bool ok = false;
    const int v = t.toInt(&ok);
    return ok ? v : 0;
}

QNetworkRequest githubRequest(const QUrl& url) {
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("DJMantra-Updater"));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
            QNetworkRequest::NoLessSafeRedirectPolicy);
    return request;
}

QString appBundlePath() {
    // .../DJ Mantra.app/Contents/MacOS -> .../DJ Mantra.app
    QDir dir(QCoreApplication::applicationDirPath());
    dir.cdUp();
    dir.cdUp();
    return dir.absolutePath();
}

} // namespace

Updater::Updater(QWidget* pMainWindow)
        : QObject(pMainWindow),
          m_pMainWindow(pMainWindow),
          m_pNam(new QNetworkAccessManager(this)),
          m_newVersion(0) {
}

// static
void Updater::checkAtStart(QWidget* pMainWindow) {
    if (!appBundlePath().endsWith(QStringLiteral(".app"))) {
        qInfo() << "[Updater] not running from an app bundle, no update check";
        return;
    }
    auto* pUpdater = new Updater(pMainWindow);
    QTimer::singleShot(5000, pUpdater, &Updater::start);
}

void Updater::start() {
    const QUrl url(QStringLiteral("https://api.github.com/repos/%1/releases/latest")
                    .arg(QLatin1String(kRepo)));
    QNetworkReply* pReply = m_pNam->get(githubRequest(url));
    connect(pReply, &QNetworkReply::finished, this, &Updater::slotLatestRead);
}

void Updater::slotLatestRead() {
    auto* pReply = qobject_cast<QNetworkReply*>(sender());
    if (!pReply) {
        return;
    }
    pReply->deleteLater();
    if (pReply->error() != QNetworkReply::NoError) {
        qInfo() << "[Updater] no answer from GitHub:" << pReply->errorString();
        return;
    }
    const QJsonObject release = QJsonDocument::fromJson(pReply->readAll()).object();
    const QString tag = release.value(QStringLiteral("tag_name")).toString();
    const int latest = versionFromTag(tag);
    qInfo() << "[Updater] latest release" << tag << "this build v" << kVersion;
    if (latest <= kVersion) {
        return;
    }
    QString dmgUrl;
    const QJsonArray assets = release.value(QStringLiteral("assets")).toArray();
    for (const auto& asset : assets) {
        const QJsonObject a = asset.toObject();
        if (a.value(QStringLiteral("name")).toString().endsWith(QStringLiteral(".dmg"))) {
            dmgUrl = a.value(QStringLiteral("browser_download_url")).toString();
            break;
        }
    }
    if (dmgUrl.isEmpty()) {
        qInfo() << "[Updater] release" << tag << "has no dmg";
        return;
    }
    m_newVersion = latest;

    const QString note = release.value(QStringLiteral("name")).toString();
    QMessageBox box(m_pMainWindow);
    box.setIcon(QMessageBox::Question);
    box.setWindowTitle(QStringLiteral("DJ Mantra"));
    box.setText(QStringLiteral("DJ Mantra v%1 is ready. You have v%2.\nDo you want to update?")
                    .arg(latest)
                    .arg(kVersion));
    if (!note.isEmpty()) {
        box.setInformativeText(note);
    }
    QPushButton* pUpdate = box.addButton(QStringLiteral("Update"), QMessageBox::AcceptRole);
    box.addButton(QStringLiteral("Later"), QMessageBox::RejectRole);
    box.setDefaultButton(pUpdate);
    box.exec();
    if (box.clickedButton() != pUpdate) {
        qInfo() << "[Updater] Later";
        return;
    }

    const QString cacheDir =
            QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) +
            QStringLiteral("/org.mantraproduction.djmantra/update/v%1").arg(latest);
    QDir().mkpath(cacheDir);
    m_dmgPath = cacheDir + QStringLiteral("/DJMantra.dmg");
    if (QFile::exists(m_dmgPath) && QFile(m_dmgPath).size() > 1000000) {
        install(m_dmgPath);
        return;
    }
    qInfo() << "[Updater] downloading" << dmgUrl;
    QNetworkReply* pDmgReply = m_pNam->get(githubRequest(QUrl(dmgUrl)));
    connect(pDmgReply, &QNetworkReply::finished, this, &Updater::slotDmgRead);
}

void Updater::slotDmgRead() {
    auto* pReply = qobject_cast<QNetworkReply*>(sender());
    if (!pReply) {
        return;
    }
    pReply->deleteLater();
    if (pReply->error() != QNetworkReply::NoError) {
        qWarning() << "[Updater] download failed:" << pReply->errorString();
        QMessageBox::warning(m_pMainWindow,
                QStringLiteral("DJ Mantra"),
                QStringLiteral("The update could not be downloaded:\n%1")
                        .arg(pReply->errorString()));
        return;
    }
    QFile file(QString(m_dmgPath + QStringLiteral(".part")));
    if (!file.open(QIODevice::WriteOnly) || file.write(pReply->readAll()) < 0) {
        qWarning() << "[Updater] cannot write" << file.fileName();
        return;
    }
    file.close();
    QFile::remove(m_dmgPath);
    QFile::rename(file.fileName(), m_dmgPath);
    install(m_dmgPath);
}

void Updater::install(const QString& dmgPath) {
    const QString scriptPath = QFileInfo(dmgPath).absolutePath() + QStringLiteral("/swap.sh");
    QFile script(scriptPath);
    if (!script.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qWarning() << "[Updater] cannot write" << scriptPath;
        return;
    }
    script.write(kSwapScript);
    script.close();
    const QStringList args{scriptPath,
            QString::number(QCoreApplication::applicationPid()),
            appBundlePath(),
            dmgPath};
    if (!QProcess::startDetached(QStringLiteral("/bin/bash"), args)) {
        qWarning() << "[Updater] cannot start the swap script";
        return;
    }
    qInfo() << "[Updater] installing v" << m_newVersion << "after DJ Mantra quits";
    if (m_pMainWindow) {
        m_pMainWindow->close();
    } else {
        QCoreApplication::quit();
    }
}

} // namespace djmantra
