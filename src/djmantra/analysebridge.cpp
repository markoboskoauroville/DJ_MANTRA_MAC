// DJ Mantra for Mac: "Analyse with djay Pro" (library action, queued).
// Copyright (C) 2026 Marko Bosko. Part of DJ Mantra, a modified version of Mixxx.
// License: GPL-2.0-or-later (see COPYING and LICENSE).
#include "djmantra/analysebridge.h"

#include <QApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMessageBox>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QTimer>
#include <algorithm>

#include "audio/frame.h"
#include "audio/types.h"
#include "library/library.h"
#include "library/trackcollectionmanager.h"
#include "mixer/basetrackplayer.h"
#include "moc_analysebridge.cpp"
#include "track/beats.h"
#include "track/bpm.h"
#include "track/cue.h"
#include "track/keyfactory.h"
#include "track/keyutils.h"
#include "track/track.h"
#include "util/color/rgbcolor.h"

namespace djmantra {

namespace {

constexpr int kTimeoutMs = 20 * 60 * 1000; // djay may take a while on a long file
constexpr int kSectionCueFirst = 0;        // hot cues 1..8 (index 0..7): sections
constexpr int kSectionCueCount = 8;
constexpr int kDjayCueFirst = 8; // hot cues 9..16 (index 8..15): djay's own cue points
constexpr int kDjayCueCount = 8;
const QString kOurs = QStringLiteral(" · ours");
const QString kDjay = QStringLiteral(" · djay");
const QString kCommentTag = QStringLiteral("[DJ Mantra]");

// Mixxx builds with -ffast-math: no NaN tests, a sentinel for "no value".
constexpr double kNone = -1.0e9;
inline bool none(double x) {
    return x < -1.0e8;
}

// A number given plain (124.0) or as an object ({"value": 124.0, "source": "djay"}).
double number(const QJsonValue& v, double fallback = kNone) {
    if (v.isDouble()) {
        return v.toDouble();
    }
    if (v.isObject()) {
        const QJsonObject o = v.toObject();
        for (const char* k : {"value", "bpm", "time", "seconds", "start"}) {
            if (o.value(QLatin1String(k)).isDouble()) {
                return o.value(QLatin1String(k)).toDouble();
            }
        }
    }
    if (v.isString()) {
        bool ok = false;
        const double d = v.toString().toDouble(&ok);
        return ok ? d : fallback;
    }
    return fallback;
}

QString sourceOf(const QJsonValue& v, const QString& fallback) {
    if (v.isObject()) {
        const QString s = v.toObject().value(QStringLiteral("source")).toString();
        if (!s.isEmpty()) {
            return s;
        }
    }
    return fallback;
}

int pitchClass(QString name) {
    name = name.trimmed();
    if (name.isEmpty()) {
        return -1;
    }
    static const QHash<QString, int> kBase{{"C", 0}, {"D", 2}, {"E", 4}, {"F", 5}, {"G", 7}, {"A", 9}, {"B", 11}};
    int pc = kBase.value(name.left(1).toUpper(), -1);
    if (pc < 0) {
        return -1;
    }
    const QString acc = name.mid(1, 1);
    if (acc == "#" || acc == QStringLiteral("♯")) {
        pc += 1;
    } else if (acc == "b" || acc == QStringLiteral("♭")) {
        pc -= 1;
    }
    return (pc + 12) % 12;
}

// Mixxx ChromaticKey: C major = 1 .. B major = 12, C minor = 13 .. B minor = 24.
mixxx::track::io::key::ChromaticKey chromatic(int tonicPc, bool minor) {
    if (tonicPc < 0) {
        return mixxx::track::io::key::INVALID;
    }
    return static_cast<mixxx::track::io::key::ChromaticKey>((minor ? 13 : 1) + tonicPc);
}

mixxx::track::io::key::ChromaticKey keyFromJson(const QJsonValue& v) {
    using namespace mixxx::track::io::key;
    if (v.isObject()) {
        const QJsonObject o = v.toObject();
        const QString mode = o.value(QStringLiteral("mode")).toString().toLower();
        const int pc = pitchClass(o.value(QStringLiteral("tonic")).toString());
        if (pc >= 0 && !mode.isEmpty()) {
            return chromatic(pc, mode.startsWith(QStringLiteral("min")));
        }
        // djay's keySignatureIndex: 2*pc = major on pc, 2*pc+1 = its relative minor.
        if (o.value(QStringLiteral("index")).isDouble()) {
            const int i = o.value(QStringLiteral("index")).toInt(-1);
            if (i >= 0 && i < 24) {
                const int majorPc = i / 2;
                return (i % 2 == 0) ? chromatic(majorPc, false) : chromatic((majorPc + 9) % 12, true);
            }
        }
        for (const char* k : {"camelot", "name", "text"}) {
            const QString t = o.value(QLatin1String(k)).toString();
            if (!t.isEmpty()) {
                const ChromaticKey key = KeyUtils::guessKeyFromText(t);
                if (key != INVALID) {
                    return key;
                }
            }
        }
        return INVALID;
    }
    if (v.isString()) {
        return KeyUtils::guessKeyFromText(v.toString());
    }
    return mixxx::track::io::key::INVALID;
}

// A colour per kind of section, after the books recipe's names.
mixxx::RgbColor sectionColor(const QString& name) {
    const QString n = name.toLower();
    if (n.contains(QLatin1String("intro"))) {
        return mixxx::RgbColor(0x2F80ED);
    }
    if (n.contains(QLatin1String("outro"))) {
        return mixxx::RgbColor(0x6B5BD6);
    }
    if (n.contains(QLatin1String("break")) || n.contains(QLatin1String("bridge"))) {
        return mixxx::RgbColor(0x27AE60);
    }
    if (n.contains(QLatin1String("build"))) {
        return mixxx::RgbColor(0xF2C94C);
    }
    if (n.contains(QLatin1String("drop")) || n.contains(QLatin1String("chorus")) || n.contains(QLatin1String("peak"))) {
        return mixxx::RgbColor(0xEB5757);
    }
    if (n.contains(QLatin1String("verse"))) {
        return mixxx::RgbColor(0x56CCF2);
    }
    return mixxx::RgbColor(0xF2994A);
}

bool isOurs(const CuePointer& pCue) {
    const QString l = pCue->getLabel();
    return l.endsWith(kOurs) || l.endsWith(kDjay);
}

QString fmtTime(double s) {
    const int m = static_cast<int>(s) / 60;
    return QStringLiteral("%1:%2").arg(m).arg(s - m * 60, 4, 'f', 1, QLatin1Char('0'));
}

bool processRunning(const QString& pattern) {
    QProcess p;
    p.start(QStringLiteral("/usr/bin/pgrep"), {QStringLiteral("-f"), pattern});
    p.waitForFinished(3000);
    return p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

const QString kDjayExe = QStringLiteral("/Applications/djay Pro.app/Contents/MacOS");

// The shared song sidecar (djayan, schema mantra-song-analysis/1): <song>.analysis.json next to the song,
// or ~/Library/Application Support/Mantra/analysis/<sha256 of the first MB>.json.
QString sidecarPath(const QString& location, const QJsonObject& r) {
    const QString given = r.value(QStringLiteral("sidecar")).toString();
    if (!given.isEmpty() && QFileInfo::exists(given)) {
        return given;
    }
    const QString next = location + QStringLiteral(".analysis.json");
    if (QFileInfo::exists(next)) {
        return next;
    }
    QFile f(location);
    if (f.open(QIODevice::ReadOnly)) {
        const QByteArray sha = QCryptographicHash::hash(f.read(1 << 20), QCryptographicHash::Sha256).toHex();
        const QString fb = QDir::homePath() +
                QStringLiteral("/Library/Application Support/Mantra/analysis/") +
                QString::fromLatin1(sha) + QStringLiteral(".json");
        if (QFileInfo::exists(fb)) {
            return fb;
        }
    }
    return QString();
}

// djay Pro's own sections (Marko 13.12.2026: djay's sections are the source of truth for DJ Mantra):
// "djay_sections" in djayan's result or in the sidecar. Empty when djay's are not there yet.
QJsonArray djaySections(const QString& location, const QJsonObject& r) {
    QJsonArray a = r.value(QStringLiteral("djay_sections")).toArray();
    if (!a.isEmpty()) {
        return a;
    }
    const QString p = sidecarPath(location, r);
    if (p.isEmpty()) {
        return a;
    }
    QFile f(p);
    if (!f.open(QIODevice::ReadOnly)) {
        return a;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    return doc.object().value(QStringLiteral("djay_sections")).toArray();
}

bool sidecarHasDjaySections(const QString& location) {
    QFile f(location + QStringLiteral(".analysis.json"));
    if (!f.open(QIODevice::ReadOnly)) {
        return false;
    }
    const QByteArray all = f.readAll();
    const int i = all.indexOf("\"djay_sections\"");
    if (i < 0) {
        return false;
    }
    const int j = all.indexOf('[', i);
    return j > 0 && j + 1 < all.size() && all.mid(j + 1, 8).trimmed().startsWith('{');
}

} // namespace

DjayAnalysis* DjayAnalysis::instance() {
    static QPointer<DjayAnalysis> s_pInstance;
    if (!s_pInstance) {
        s_pInstance = new DjayAnalysis(qApp);
    }
    return s_pInstance;
}

DjayAnalysis::DjayAnalysis(QObject* pParent)
        : QObject(pParent) {
}

QString DjayAnalysis::djayanPath() {
    const QString env = qEnvironmentVariable("DJAYAN");
    if (!env.isEmpty() && QFileInfo(env).isExecutable()) {
        return env;
    }
    const QString home = QDir::homePath();
    const QStringList dirs{home + "/.local/bin",
            "/opt/homebrew/bin",
            "/usr/local/bin",
            home + "/Developer/DJAY_ANALYSIS_PRIVATE/bin"};
    const QString found = QStandardPaths::findExecutable(QStringLiteral("djayan"), dirs);
    return found.isEmpty() ? QStandardPaths::findExecutable(QStringLiteral("djayan")) : found;
}

void DjayAnalysis::enqueue(const TrackPointerList& tracks) {
    if (djayanPath().isEmpty()) {
        QMessageBox::warning(QApplication::activeWindow(),
                tr("Analyse with djay Pro"),
                tr("The djay analysis tool (djayan) is not installed on this Mac.\n"
                   "It lives in the repository DJAY_ANALYSIS_PRIVATE (bin/djayan, "
                   "linked into ~/.local/bin)."));
        return;
    }
    for (const auto& pTrack : tracks) {
        add(pTrack, true);
    }
    qInfo() << "[DJ Mantra djay] queued" << tracks.size() << "track(s), pending" << pending();
}

void DjayAnalysis::watchDeck(BaseTrackPlayer* pPlayer) {
    connect(pPlayer, &BaseTrackPlayer::newTrackLoaded, this, [this](TrackPointer pTrack) {
        if (!pTrack || djayanPath().isEmpty()) {
            return;
        }
        const QString comment = pTrack->getComment();
        // Already done, unless djay's own sections have arrived since ours were used.
        if (comment.contains(kCommentTag) &&
                !(comment.contains(QStringLiteral("sections ours")) &&
                        sidecarHasDjaySections(pTrack->getLocation()))) {
            return;
        }
        qInfo() << "[DJ Mantra djay] loaded without analysis, queued quietly" << pTrack->getLocation();
        add(pTrack, false);
    });
}

void DjayAnalysis::setLibrary(Library* pLibrary) {
    m_pLibrary = pLibrary;
}

void DjayAnalysis::add(const TrackPointer& pTrack, bool send) {
    if (!pTrack || pTrack->getLocation().isEmpty()) {
        return;
    }
    if (pTrack == m_pCurrent) {
        return;
    }
    for (auto& job : m_queue) {
        if (job.pTrack == pTrack) {
            job.send = job.send || send;
            return;
        }
    }
    const bool idle = !m_pCurrent && m_queue.isEmpty();
    if (idle) {
        m_done = 0;
        m_failed = 0;
        m_total = 0;
        m_report.clear();
        m_djayWasRunning = processRunning(kDjayExe);
    }
    m_queue.append(Job{pTrack, send});
    if (send) {
        ++m_total; // only the menu's jobs are counted in the message at the end
    }
    if (idle) {
        startNext();
    }
}

void DjayAnalysis::startNext() {
    if (m_queue.isEmpty()) {
        m_pCurrent.reset();
        finishQueue();
        return;
    }
    const Job job = m_queue.takeFirst();
    m_pCurrent = job.pTrack;
    m_currentSend = job.send;
    emit progress(m_done + m_failed, m_total, m_pCurrent->getTitle());
    auto* pProcess = new QProcess(this);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("PATH"),
            QDir::homePath() + "/.local/bin:" + QDir::homePath() +
                    "/.pyenv/shims:/opt/miniconda3/bin:/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:" +
                    env.value(QStringLiteral("PATH")));
    pProcess->setProcessEnvironment(env);
    pProcess->setProcessChannelMode(QProcess::SeparateChannels);
    connect(pProcess,
            &QProcess::finished,
            this,
            &DjayAnalysis::slotFinished);
    m_pProcess = pProcess;
    m_timer.start();
    const QString exe = djayanPath();
    qInfo() << "[DJ Mantra djay] analyse" << m_pCurrent->getLocation() << "with" << exe;
    // Low priority: the audio engine always comes first.
    QStringList args{QStringLiteral("-n"),
            QStringLiteral("10"),
            exe,
            QStringLiteral("analyze"),
            m_pCurrent->getLocation()};
    if (m_currentSend) {
        args << QStringLiteral("--send");
    }
    args << QStringLiteral("--json");
    pProcess->start(QStringLiteral("/usr/bin/nice"), args);
    // A watchdog: a stuck run never blocks the queue.
    QPointer<QProcess> guard(pProcess);
    QTimer::singleShot(kTimeoutMs, this, [guard]() {
        if (guard && guard->state() != QProcess::NotRunning) {
            qWarning() << "[DJ Mantra djay] timeout, stopping djayan";
            guard->kill();
        }
    });
}

void DjayAnalysis::slotFinished(int exitCode, QProcess::ExitStatus status) {
    QProcess* pProcess = m_pProcess;
    if (!pProcess || !m_pCurrent) {
        return;
    }
    const QByteArray out = pProcess->readAllStandardOutput();
    const QByteArray err = pProcess->readAllStandardError();
    pProcess->deleteLater();
    const QString title = m_pCurrent->getTitle().isEmpty()
            ? QFileInfo(m_pCurrent->getLocation()).fileName()
            : m_pCurrent->getTitle();
    // The JSON is the last {...} object on stdout (djayan may print progress lines first).
    QJsonObject result;
    const int start = out.indexOf('{');
    if (start >= 0) {
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(out.mid(start), &parseError);
        if (doc.isObject()) {
            result = doc.object();
        }
    }
    if (status != QProcess::NormalExit || result.isEmpty()) {
        m_failed += m_currentSend ? 1 : 0;
        m_report << tr("%1: failed (exit %2) %3")
                            .arg(title)
                            .arg(exitCode)
                            .arg(QString::fromUtf8(err.right(300)).trimmed());
        qWarning() << "[DJ Mantra djay] failed" << title << exitCode << err.right(500);
    } else {
        const QString line = applyResult(m_pCurrent, result);
        if (m_pLibrary) {
            m_pLibrary->trackCollectionManager()->saveTrack(m_pCurrent);
        }
        m_done += m_currentSend ? 1 : 0;
        m_report << title + QStringLiteral(": ") + line.mid(kCommentTag.size() + 1);
        qInfo() << "[DJ Mantra djay] done" << title << line << m_timer.elapsed() << "ms";
    }
    m_pCurrent.reset();
    startNext();
}

void DjayAnalysis::finishQueue() {
    if (m_total == 0) {
        return;
    }
    if (!m_djayWasRunning && processRunning(kDjayExe)) {
        // We started djay Pro for this queue: quit it again.
        QProcess::startDetached(QStringLiteral("/usr/bin/osascript"),
                {QStringLiteral("-e"),
                        QStringLiteral("tell application id "
                                       "\"com.algoriddim.djay-iphone-free\" to quit")});
    }
    emit progress(m_done + m_failed, m_total, QString());
    auto* pBox = new QMessageBox(QMessageBox::Information,
            tr("Analyse with djay Pro"),
            tr("%1 of %2 track(s) analysed, %3 failed.")
                    .arg(m_done)
                    .arg(m_total)
                    .arg(m_failed),
            QMessageBox::Ok,
            QApplication::activeWindow());
    pBox->setDetailedText(m_report.join(QStringLiteral("\n")));
    pBox->setAttribute(Qt::WA_DeleteOnClose);
    pBox->setModal(false);
    pBox->show();
    m_total = 0;
}

// static
QString DjayAnalysis::applyResult(const TrackPointer& pTrack, const QJsonObject& r) {
    QStringList said;
    const mixxx::audio::SampleRate sampleRate = pTrack->getSampleRate();
    const double duration = number(r.value(QStringLiteral("duration")), pTrack->getDuration());

    // BPM and beat grid.
    const QJsonValue bpmV = r.value(QStringLiteral("bpm"));
    const QJsonObject grid = r.value(QStringLiteral("beatgrid")).toObject();
    double bpm = number(bpmV, 0);
    QString bpmSource = sourceOf(bpmV, QStringLiteral("djay"));
    if (!(bpm > 0) && grid.value(QStringLiteral("bpm")).isDouble()) {
        bpm = grid.value(QStringLiteral("bpm")).toDouble();
        bpmSource = sourceOf(grid, bpmSource);
    }
    double firstBeat = kNone;
    for (const char* k : {"first_downbeat", "firstDownbeat", "first_beat", "firstBeat", "offset"}) {
        if (grid.contains(QLatin1String(k))) {
            firstBeat = number(grid.value(QLatin1String(k)));
            break;
        }
    }
    const QJsonArray beatsArr = grid.value(QStringLiteral("beats")).toArray();
    if (none(firstBeat) && !beatsArr.isEmpty()) {
        firstBeat = number(beatsArr.first());
    }
    QString gridSource = grid.value(QStringLiteral("phase_source")).toString();
    if (gridSource.isEmpty()) {
        gridSource = sourceOf(grid, QStringLiteral("ours"));
    }
    if (bpm > 0 && sampleRate.isValid()) {
        if (none(firstBeat) || firstBeat < 0) {
            firstBeat = 0;
        }
        const auto pBeats = mixxx::Beats::fromConstTempo(sampleRate,
                mixxx::audio::FramePos(firstBeat * sampleRate.value()),
                mixxx::Bpm(bpm),
                QStringLiteral("djmantra-djay"));
        if (pTrack->isBpmLocked()) {
            pTrack->setBpmLocked(false);
        }
        if (pBeats && pTrack->trySetAndLockBeats(pBeats)) {
            said << QStringLiteral("BPM %1 %2").arg(bpm, 0, 'f', 2).arg(bpmSource);
            said << QStringLiteral("grid from %1 (%2)").arg(fmtTime(firstBeat), gridSource);
        }
    } else if (bpm > 0) {
        pTrack->trySetBpm(bpm);
        said << QStringLiteral("BPM %1 %2 (no grid: sample rate unknown)")
                        .arg(bpm, 0, 'f', 2)
                        .arg(bpmSource);
    } else {
        said << QStringLiteral("BPM Mixxx");
    }

    // Key.
    const QJsonValue keyV = r.value(QStringLiteral("key"));
    const auto key = keyFromJson(keyV);
    if (key != mixxx::track::io::key::INVALID) {
        pTrack->setKeys(KeyFactory::makeBasicKeys(key, mixxx::track::io::key::USER));
        said << QStringLiteral("key %1 %2")
                        .arg(KeyUtils::keyToString(key, KeyUtils::KeyNotation::Lancelot),
                                sourceOf(keyV, QStringLiteral("djay")));
    } else {
        said << QStringLiteral("key Mixxx");
    }

    // Old cues of ours go; the user's own cues stay.
    for (const auto& pCue : pTrack->getCuePoints()) {
        if (pCue->getType() == mixxx::CueType::HotCue && isOurs(pCue)) {
            pTrack->removeCue(pCue);
        }
    }
    QSet<int> taken;
    for (const auto& pCue : pTrack->getCuePoints()) {
        if (pCue->getType() == mixxx::CueType::HotCue) {
            taken.insert(pCue->getHotCue());
        }
    }
    auto toFrame = [&](double s) {
        return mixxx::audio::FramePos(s * sampleRate.value());
    };

    // Sections -> hot cues 1..8, intro and outro cues.
    // djay Pro's own sections first (the source of truth), ours only when djay's are missing.
    // djayan schema (13.12.2026): "sections" = the truth named by "sections_truth" (djay when djay's are read),
    // "ours_sections" = ours; older results had ours in "sections".
    QJsonArray sections = djaySections(pTrack->getLocation(), r);
    QString sectionsFrom = QStringLiteral("djay");
    if (sections.isEmpty() && r.value(QStringLiteral("sections_truth")).toString() == QStringLiteral("djay")) {
        sections = r.value(QStringLiteral("sections")).toArray();
    }
    if (sections.isEmpty()) {
        sectionsFrom = QStringLiteral("ours");
        sections = r.value(QStringLiteral("ours_sections")).toArray();
        if (sections.isEmpty() && !r.contains(QStringLiteral("sections_truth"))) {
            sections = r.value(QStringLiteral("sections")).toArray();
        }
    }
    if (!sections.isEmpty() && sampleRate.isValid()) {
        QString secSource = sectionsFrom;
        int slot = kSectionCueFirst;
        for (const auto& sv : sections) {
            const QJsonObject s = sv.toObject();
            const double start = number(s.value(QStringLiteral("start")));
            if (none(start)) {
                continue;
            }
            const QString src = s.value(QStringLiteral("source")).toString(sectionsFrom);
            secSource = src;
            // djayan: "kind" (intro, main, break, peak, outro) and "label" (A, B, ... same music).
            QString name = s.value(QStringLiteral("name")).toString();
            if (name.isEmpty()) {
                const QString kind = s.value(QStringLiteral("kind")).toString();
                const QString label = s.value(QStringLiteral("label")).toString();
                name = kind.isEmpty() ? QStringLiteral("Section")
                                      : kind.left(1).toUpper() + kind.mid(1);
                if (!label.isEmpty()) {
                    name += QStringLiteral(" ") + label;
                }
            }
            while (slot < kSectionCueFirst + kSectionCueCount && taken.contains(slot)) {
                ++slot;
            }
            if (slot >= kSectionCueFirst + kSectionCueCount) {
                break;
            }
            auto pCue = pTrack->createAndAddCue(mixxx::CueType::HotCue,
                    slot,
                    toFrame(start),
                    mixxx::audio::FramePos(),
                    sectionColor(name));
            if (pCue) {
                pCue->setLabel(name + QStringLiteral(" · ") + src);
                taken.insert(slot);
            }
            ++slot;
        }
        // Intro = the first section, outro = the last one: Auto DJ ("Full Intro + Outro")
        // then starts the next track on a section boundary and fades across whole sections.
        const QJsonObject first = sections.first().toObject();
        const QJsonObject last = sections.last().toObject();
        const double introStart = number(first.value(QStringLiteral("start")), 0);
        double introEnd = number(first.value(QStringLiteral("end")));
        if (none(introEnd) && sections.size() > 1) {
            introEnd = number(sections.at(1).toObject().value(QStringLiteral("start")));
        }
        const double outroStart = number(last.value(QStringLiteral("start")));
        double outroEnd = number(last.value(QStringLiteral("end")), duration);
        if (none(outroEnd) || outroEnd <= 0) {
            outroEnd = duration;
        }
        if (!none(introEnd) && introEnd > introStart) {
            pTrack->removeCuesOfType(mixxx::CueType::Intro);
            pTrack->createAndAddCue(mixxx::CueType::Intro,
                    Cue::kNoHotCue,
                    toFrame(introStart),
                    toFrame(introEnd));
        }
        if (sections.size() > 1 && !none(outroStart) && outroEnd > outroStart) {
            pTrack->removeCuesOfType(mixxx::CueType::Outro);
            pTrack->createAndAddCue(mixxx::CueType::Outro,
                    Cue::kNoHotCue,
                    toFrame(outroStart),
                    toFrame(outroEnd));
        }
        said << QStringLiteral("%1 sections %2").arg(sections.size()).arg(secSource);
    } else {
        said << QStringLiteral("no sections");
    }

    // djay's own cue points -> hot cues 9..16.
    // djayan: "cues": {"user": [seconds...], "magic": {...}, "source": "djay"} (or a plain array).
    const QJsonValue cuesV = r.value(QStringLiteral("cues"));
    const QJsonArray cues = cuesV.isArray()
            ? cuesV.toArray()
            : cuesV.toObject().value(QStringLiteral("user")).toArray();
    if (!cues.isEmpty() && sampleRate.isValid()) {
        int slot = kDjayCueFirst;
        int n = 0;
        for (const auto& cv : cues) {
            const double t = number(cv);
            if (none(t) || t < 0) {
                continue;
            }
            ++n;
            while (slot < kDjayCueFirst + kDjayCueCount && taken.contains(slot)) {
                ++slot;
            }
            if (slot >= kDjayCueFirst + kDjayCueCount) {
                break;
            }
            auto pCue = pTrack->createAndAddCue(mixxx::CueType::HotCue,
                    slot,
                    toFrame(t),
                    mixxx::audio::FramePos(),
                    mixxx::RgbColor(0xBDBDBD));
            if (pCue) {
                pCue->setLabel(QStringLiteral("Cue %1").arg(n) + kDjay);
                taken.insert(slot);
            }
            ++slot;
        }
        said << QStringLiteral("%1 djay cues").arg(n);
    }

    // Main cue: djay's magic start, else the first downbeat.
    QJsonObject magic = r.value(QStringLiteral("magic")).toObject();
    if (magic.isEmpty()) {
        magic = cuesV.toObject().value(QStringLiteral("magic")).toObject();
    }
    const double magicStart = number(magic.value(QStringLiteral("magicStartCueTime")));
    if (sampleRate.isValid()) {
        if (!none(magicStart) && magicStart >= 0) {
            pTrack->setMainCuePosition(toFrame(magicStart));
            said << QStringLiteral("start cue %1 djay").arg(fmtTime(magicStart));
        } else if (!none(firstBeat) && firstBeat >= 0 && bpm > 0) {
            pTrack->setMainCuePosition(toFrame(firstBeat));
        }
    }

    // The sources, visible in the library's Comment column.
    const QString line = kCommentTag + QStringLiteral(" ") + said.join(QStringLiteral(" · "));
    QStringList lines = pTrack->getComment().split(QLatin1Char('\n'));
    lines.erase(std::remove_if(lines.begin(),
                        lines.end(),
                        [](const QString& l) { return l.startsWith(kCommentTag); }),
            lines.end());
    while (!lines.isEmpty() && lines.last().trimmed().isEmpty()) {
        lines.removeLast();
    }
    lines.append(line);
    pTrack->setComment(lines.join(QLatin1Char('\n')).trimmed());
    return line;
}

} // namespace djmantra
