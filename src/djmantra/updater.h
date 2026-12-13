// DJ Mantra for Mac: asks to update at start (MANTRA_MANIFEST modules/update-at-start.md).
// Copyright (C) 2026 Marko Bosko. Part of DJ Mantra, a modified version of Mixxx.
// License: GPL-2.0-or-later (see COPYING and LICENSE).
#pragma once

#include <QObject>
#include <QPointer>
#include <QString>
#include <QWidget>

class QNetworkAccessManager;
class QNetworkReply;

namespace djmantra {

// The whole-number version of this DJ Mantra build (v1, v2, ...). Bumped with every release.
constexpr int kVersion = 3;
// The public repository whose GitHub release "Latest" carries the next version.
constexpr const char* kRepo = "markoboskoauroville/DJ_MANTRA_MAC";

// A few seconds after start: reads the Latest release of kRepo. A tag vN with N > kVersion and a
// .dmg asset: "DJ Mantra vN is ready. You have vM. Do you want to update?" Update downloads the dmg,
// quits DJ Mantra and lets a small shell script swap the app in place (signed "Mantra Apps"), then
// opens it again. Nothing newer, no network: silent.
class Updater : public QObject {
    Q_OBJECT
  public:
    explicit Updater(QWidget* pMainWindow);
    static void checkAtStart(QWidget* pMainWindow);

  private slots:
    void slotLatestRead();
    void slotDmgRead();

  private:
    void start();
    void install(const QString& dmgPath);

    QPointer<QWidget> m_pMainWindow;
    QNetworkAccessManager* m_pNam;
    int m_newVersion;
    QString m_dmgPath;
};

} // namespace djmantra
