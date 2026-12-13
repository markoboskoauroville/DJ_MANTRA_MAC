// DJ Mantra for Mac: "Analyse with djay Pro" (library action, queued).
// Copyright (C) 2026 Marko Bosko. Part of DJ Mantra, a modified version of Mixxx.
// License: GPL-2.0-or-later (see COPYING and LICENSE).
//
// Each queued track is handed to the shared tool `djayan analyze <file> --json`
// (repo DJAY_ANALYSIS_PRIVATE): it sends the file to djay Pro, lets djay analyse it, reads djay's
// own library (a read-only copy) and adds our own analysis where djay keeps nothing readable.
// The result is written into the Mixxx track:
//   BPM + beat grid (djay BPM, first downbeat ours or djay) -> Mixxx beats, locked
//   key (djay)                                              -> Mixxx key (Lancelot/Camelot shown)
//   sections (ours)                                         -> hot cues 1..8 named "<Section> · ours",
//                                                              intro and outro cues (Auto DJ mixes on them)
//   djay's own cue points                                   -> hot cues 9..16 "Cue N · djay"
//   djay's magic start cue                                  -> main cue
// The source of every value stays visible in the track comment, one line "[DJ Mantra] ...".
#pragma once

#include <QElapsedTimer>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QProcess>

#include "track/track_decl.h"

class BaseTrackPlayer;
class Library;

namespace djmantra {

class DjayAnalysis : public QObject {
    Q_OBJECT
  public:
    static DjayAnalysis* instance();

    // From the track menu: djay Pro is asked to analyse a song it does not know yet (--send).
    void enqueue(const TrackPointerList& tracks);
    // A deck: a loaded track with no "[DJ Mantra]" line yet is analysed quietly, with what djay
    // already has stored plus our sections and grid phase (never opens djay by itself).
    void watchDeck(BaseTrackPlayer* pPlayer);
    // Results are saved to the library database at once (a loaded track is otherwise saved only
    // when it leaves the track cache).
    void setLibrary(Library* pLibrary);
    int pending() const {
        return m_queue.size() + (m_pCurrent ? 1 : 0);
    }

    // Applies one djayan JSON result to a track. Returns the comment line written.
    static QString applyResult(const TrackPointer& pTrack, const QJsonObject& result);

    static QString djayanPath();

  signals:
    void progress(int done, int total, const QString& text);

  private slots:
    void slotFinished(int exitCode, QProcess::ExitStatus status);

  private:
    explicit DjayAnalysis(QObject* pParent);
    struct Job {
        TrackPointer pTrack;
        bool send;
    };
    void add(const TrackPointer& pTrack, bool send);
    void startNext();
    void finishQueue();

    QList<Job> m_queue;
    TrackPointer m_pCurrent;
    bool m_currentSend = false;
    QPointer<Library> m_pLibrary;
    QPointer<QProcess> m_pProcess;
    int m_done = 0;
    int m_failed = 0;
    int m_total = 0;
    bool m_djayWasRunning = true;
    QStringList m_report;
    QElapsedTimer m_timer;
};

} // namespace djmantra
