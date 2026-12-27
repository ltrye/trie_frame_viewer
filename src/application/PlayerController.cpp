#include "PlayerController.h"
#include "domain/ProjectDocument.h"
#include "media/PlaybackTrace.h"
#include <QFileInfo>
#include <QJsonArray>
#include <algorithm>
#include <cmath>
#include <utility>

namespace tfv {
PlayerController::PlayerController(Preferences& preferences, QObject* parent)
    : QObject(parent), m_preferences(preferences), m_bookmarks(this), m_worker(this), m_audio(this),
      m_exporter(preferences.exportOptions(), this) {
    qRegisterMetaType<MediaInfo>();
    qRegisterMetaType<VideoFrame>();
    applyDecodePreferences();
    m_scrubRequests.setSingleShot(true);
    m_scrubRequests.setTimerType(Qt::PreciseTimer);
    m_scrubRequests.setInterval(m_preferences.integer("scrubIntervalMs"));
    connect(&m_scrubRequests, &QTimer::timeout, this, &PlayerController::flushScrub);
    m_scrubSettle.setSingleShot(true);
    m_scrubSettle.setTimerType(Qt::PreciseTimer);
    m_scrubSettle.setInterval(m_preferences.integer("scrubSettleMs"));
    connect(&m_scrubSettle, &QTimer::timeout, this, &PlayerController::finishScrub);
    m_timer.setInterval(4);
    connect(this, &PlayerController::playbackChanged, this,
            [this] { m_worker.setPlaybackRange(m_in, m_out, m_playing && !m_scrubbing, m_loop == "loop"); });
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, &PlayerController::tick);
    m_autosave.setInterval(30000);
    connect(&m_autosave, &QTimer::timeout, this, [this] {
        if (m_dirty && !m_projectPath.isEmpty()) {
            QString error;
            ProjectDocument::save(m_projectPath + ".autosave", m_mediaPath, state(), error);
        }
    });
    m_autosave.start();
    connect(&m_bookmarks, &BookmarkModel::edited, this, &PlayerController::markDirty);
    connect(&m_preferences, &Preferences::cacheChanged, this,
            [this] { m_worker.setBudget(qint64(m_preferences.cacheMiB()) * 1048576); });
    connect(&m_preferences, &Preferences::decoderChanged, this, &PlayerController::applyDecodePreferences);
    connect(&m_preferences, &Preferences::volumeChanged, this,
            [this] { m_audio.setVolume(m_preferences.volume()); });
    connect(&m_worker, &MediaWorker::opened, this, [this](quint64 gen, MediaInfo info) {
        if (gen != m_generation)
            return;
        if (m_openTraceSerial)
            tracePlayback("open.guiReady", m_openTraceSerial);
        m_info = info;
        m_loaded = true;
        m_loading = false;
        m_in = 0;
        m_out = info.frameCount - 1;
        m_status = "Footage loaded";
        if (!m_pendingState.isEmpty()) {
            const auto saved = m_pendingState;
            m_pendingState = {};
            if (restore(saved)) {
                m_projectPath = m_pendingProjectPath;
                m_dirty = false;
                m_status = "Project restored";
            }
        }
        emit mediaChanged();
        emit playbackChanged();
        emit statusChanged();
        emit projectChanged();
    });
    connect(&m_worker, &MediaWorker::decoded, this,
            [this](quint64 gen, quint64 epoch, int index, VideoFrame image, quint64 serial) {
                if (gen != m_generation || epoch != m_transportEpoch || image.isNull() ||
                    serial < m_presentedRequestSerial)
                    return;
                // Completed previews belong to one drag session. Keep the input
                // cursor at the latest target while showing useful in-flight work.
                // Exact/released seeks still reject every non-target result.
                if (m_scrubbing) {
                    if (!m_playing)
                        m_audio.scrub(double(index) / m_info.fps - m_audioOffset / 1000.,
                                      m_preferences.integer("scrubMilliseconds"), m_preferences.volume());
                } else if (m_playing) {
                    const bool advances = m_direction > 0 ? index >= m_frame && index <= m_requestedFrame
                                                          : index <= m_frame && index >= m_requestedFrame;
                    if (!advances)
                        return;
                    if (m_frame != index) {
                        m_frame = index;
                        emit positionChanged();
                    }
                } else if (index != m_requestedFrame)
                    return;
                m_presentedFrame = index;
                m_presentedRequestSerial = serial;
                if (m_openTraceSerial) {
                    tracePlayback("open.firstAccepted", m_openTraceSerial, index, qint64(image.identity()));
                    m_openTraceSerial = 0;
                }
                tracePlayback("gui.accepted", serial, index);
                emit frameReady(image);
                if (serial == m_playingSeekSerial && m_playingSeekSerial) {
                    m_playingSeekSerial = 0;
                    resetClock();
                }
            });
    connect(&m_worker, &MediaWorker::cacheUpdated, this,
            [this](quint64 gen, qint64 bytes, QVariantList ranges) {
                if (gen != m_generation)
                    return;
                m_cacheBytes = bytes;
                m_ranges = std::move(ranges);
                emit cacheChanged();
            });
    connect(&m_worker, &MediaWorker::audioReady, this, [this](quint64 gen, QByteArray pcm) {
        if (gen != m_generation)
            return;
        m_audio.load(std::move(pcm));
        emit mediaChanged();
        if (m_playing)
            restartAudio();
    });
    connect(&m_worker, &MediaWorker::failed, this, [this](quint64 gen, const QString& text) {
        if (gen != m_generation)
            return;
        m_loading = false;
        m_loaded = false;
        if (m_openTraceSerial) {
            tracePlayback("open.failed", m_openTraceSerial);
            m_openTraceSerial = 0;
        }
        fail(text);
        emit mediaChanged();
    });
    connect(&m_worker, &MediaWorker::frameFailed, this,
            [this](quint64 gen, quint64 serial, const QString& text) {
                if (gen != m_generation)
                    return;
                if (serial == m_playingSeekSerial && m_playingSeekSerial) {
                    m_playingSeekSerial = 0;
                    resetClock();
                }
                if (serial >= m_presentedRequestSerial && !text.isEmpty())
                    setStatus(text);
            });
    connect(&m_worker, &MediaWorker::warning, this, [this](quint64 gen, const QString& text) {
        if (gen == m_generation)
            setStatus(text);
    });
}
QString PlayerController::fileName() const {
    return QFileInfo(m_mediaPath).fileName();
}
QUrl PlayerController::suggestedProjectUrl() const {
    if (!m_loaded)
        return {};
    const QFileInfo media(m_mediaPath);
    return QUrl::fromLocalFile(media.absolutePath() + '/' + media.completeBaseName() + ".tfv");
}
void PlayerController::applyDecodePreferences() {
    const QString mode = m_preferences.decodeMode();
    m_worker.setDecodeOptions(m_preferences.decoderThreads(), mode != "software",
                              mode == "auto" ? m_preferences.integer("hardwareMinimumPixels") : 0,
                              m_preferences.integer("prefetchDelayMs"),
                              m_preferences.integer("fineScrubFrameThreshold"),
                              m_preferences.integer("prefetchRetargetFrames"));
}
QUrl PlayerController::suggestedClipUrl() const {
    if (!m_loaded)
        return {};
    const QFileInfo media(m_mediaPath);
    return QUrl::fromLocalFile(media.absolutePath() + '/' + media.completeBaseName() +
                               QString("_%1-%2.mp4").arg(m_in + 1).arg(m_out + 1));
}
bool PlayerController::exportRange(const QUrl& url) {
    if (!m_loaded)
        return false;
    return m_exporter.start(exportRequest(m_in, m_out), url);
}
ClipExportRequest PlayerController::exportRequest(int start, int end) const {
    ClipExportRequest request;
    request.source = m_mediaPath;
    request.images = m_info.sequence ? Decoder::imageSequenceFiles(m_mediaPath) : QStringList{};
    request.start = start;
    request.end = end;
    request.frameCount = m_info.frameCount;
    request.fps = m_info.fps;
    request.width = m_info.width;
    request.height = m_info.height;
    return request;
}
QUrl PlayerController::suggestedVideoExportUrl(const QString& resolutionId) const {
    if (!m_loaded)
        return {};
    for (const auto& option : m_preferences.videoExportPresets()) {
        const auto preset = option.toMap();
        if (preset.value("id").toString() != resolutionId)
            continue;
        const QFileInfo media(m_mediaPath);
        const auto size =
            preset.value("width").toInt() > 0
                ? QString("_%1x%2").arg(preset.value("width").toInt()).arg(preset.value("height").toInt())
                : QString("_source");
        return QUrl::fromLocalFile(media.absolutePath() + '/' + media.completeBaseName() + size + ".mp4");
    }
    return {};
}
bool PlayerController::exportVideo(const QUrl& url, const QString& resolutionId) {
    if (!m_loaded)
        return false;
    auto request = exportRequest(0, m_info.frameCount - 1);
    request.outputWidth = request.outputHeight = -1;
    for (const auto& option : m_preferences.videoExportPresets()) {
        const auto preset = option.toMap();
        if (preset.value("id").toString() == resolutionId) {
            request.outputWidth = preset.value("width").toInt();
            request.outputHeight = preset.value("height").toInt();
            break;
        }
    }
    return m_exporter.start(request, url);
}
QString PlayerController::mediaDescription() const {
    return QString("%1 × %2  ·  %3 fps  ·  %4")
        .arg(m_info.width)
        .arg(m_info.height)
        .arg(m_info.fps, 0, 'f', m_info.fps == int(m_info.fps) ? 0 : 2)
        .arg(m_info.codec);
}
void PlayerController::setStatus(const QString& text) {
    m_status = text;
    emit statusChanged();
}
void PlayerController::fail(const QString& text) {
    m_error = text;
    m_status = text;
    emit statusChanged();
}
void PlayerController::clearError() {
    m_error.clear();
    emit statusChanged();
}
void PlayerController::markDirty() {
    const bool dirty = m_loaded && m_bookmarks.rowCount() > 0;
    if (m_dirty == dirty)
        return;
    m_dirty = dirty;
    emit projectChanged();
}
void PlayerController::openMedia(const QUrl& url) {
    m_pendingState = {};
    m_pendingProjectPath.clear();
    open(url.toLocalFile(), false);
}
void PlayerController::open(const QString& path, bool project) {
    if (path.isEmpty())
        return;
    const auto openTime = PlaybackTrace::global().timeUs();
    resetMedia(path, project);
    m_openTraceSerial = openTime >= 0 ? m_worker.reserveRequestSerial() : 0;
    if (m_openTraceSerial)
        tracePlayback("open.request", m_openTraceSerial, -1, project, openTime);
    m_worker.open(path, m_generation, qint64(m_preferences.cacheMiB()) * 1048576,
                  qint64(m_preferences.integer("audioCacheMiB")) * 1048576, m_openTraceSerial);
}
void PlayerController::unloadMedia() {
    m_pendingState = {};
    m_pendingProjectPath.clear();
    resetMedia({}, false);
    m_worker.open({}, m_generation, qint64(m_preferences.cacheMiB()) * 1048576, 0);
}
void PlayerController::resetMedia(const QString& path, bool project) {
    if (m_openTraceSerial)
        tracePlayback("open.superseded", m_openTraceSerial);
    m_openTraceSerial = 0;
    pause();
    m_audio.load({});
    ++m_generation;
    m_transportEpoch = 0;
    m_requestedFrame = 0;
    m_presentedFrame = -1;
    m_presentedRequestSerial = 0;
    m_pendingInputSerial = 0;
    m_info = {};
    m_loaded = false;
    m_loading = !path.isEmpty();
    m_frame = 0;
    m_mediaPath = path;
    m_projectPath.clear();
    m_bookmarks.clear();
    m_dirty = false;
    m_cacheBytes = 0;
    m_ranges.clear();
    m_zoom = 1;
    m_panX = m_panY = 0;
    m_rotation = 0;
    m_flipH = m_flipV = false;
    m_in = m_out = 0;
    m_audioOffset = 0;
    m_speed = 1;
    m_error.clear();
    m_status = path.isEmpty() ? QString{} : project ? "Restoring project…" : "Opening footage…";
    emit frameReady({});
    emit mediaChanged();
    emit positionChanged();
    emit viewChanged();
    emit playbackChanged();
    emit projectChanged();
    emit cacheChanged();
    emit statusChanged();
}
void PlayerController::openProject(const QUrl& url) {
    QString path, error;
    QJsonObject saved;
    if (!ProjectDocument::load(url.toLocalFile(), saved, path, error)) {
        fail(error);
        return;
    }
    // Validate bookmarks before replacing a currently open document.
    BookmarkModel validator;
    QString validation;
    if (!saved.value("bookmarks").isArray() ||
        !validator.load(saved.value("bookmarks").toArray(), std::numeric_limits<int>::max(), validation)) {
        fail(validation.isEmpty() ? "Project has no bookmark array." : validation);
        return;
    }
    m_pendingState = saved;
    m_pendingProjectPath = url.toLocalFile();
    if (!QFileInfo::exists(path)) {
        emit relinkRequired(path);
        return;
    }
    const auto identity = saved.value("media").toObject().value("identity").toObject();
    if (!identity.isEmpty() && identity != ProjectDocument::identity(path)) {
        fail("The referenced footage has changed. Relink the original footage to preserve bookmark "
             "positions.");
        emit relinkRequired(path);
        return;
    }
    open(path, true);
}
void PlayerController::relinkMedia(const QUrl& url) {
    if (m_pendingState.isEmpty())
        return;
    const auto expected = m_pendingState.value("media").toObject().value("identity").toObject();
    if (!expected.isEmpty() && expected != ProjectDocument::identity(url.toLocalFile())) {
        fail("This file differs from the project's original footage. Select the matching source.");
        return;
    }
    open(url.toLocalFile(), true);
}
bool PlayerController::saveProject(const QUrl& url) {
    if (!m_loaded) {
        fail("Open footage before saving a project.");
        return false;
    }
    QString path = url.isEmpty() ? m_projectPath : url.toLocalFile();
    if (path.isEmpty())
        return false;
    if (!path.endsWith(".tfv", Qt::CaseInsensitive))
        path += ".tfv";
    QString error;
    if (!ProjectDocument::save(path, m_mediaPath, state(), error)) {
        fail(error);
        return false;
    }
    m_projectPath = path;
    m_dirty = false;
    m_status = "Project saved";
    emit projectChanged();
    emit statusChanged();
    return true;
}
QJsonObject PlayerController::state() const {
    return {{"bookmarks", m_bookmarks.toJson()},
            {"frame", m_frame},
            {"range", QJsonObject{{"start", m_in}, {"endInclusive", m_out}}},
            {"playback", QJsonObject{{"speed", m_speed}, {"loop", m_loop}, {"audioOffsetMs", m_audioOffset}}},
            {"view", QJsonObject{{"zoom", m_zoom},
                                 {"panX", m_panX},
                                 {"panY", m_panY},
                                 {"rotation", m_rotation},
                                 {"flipHorizontal", m_flipH},
                                 {"flipVertical", m_flipV}}}};
}
bool PlayerController::restore(const QJsonObject& obj) {
    QString error;
    if (!m_bookmarks.load(obj.value("bookmarks").toArray(), m_info.frameCount, error)) {
        fail(error);
        return false;
    }
    const auto range = obj.value("range").toObject(), playback = obj.value("playback").toObject(),
               view = obj.value("view").toObject();
    m_in = std::clamp(range.value("start").toInt(), 0, m_info.frameCount - 1);
    m_out = std::clamp(range.value("endInclusive").toInt(m_info.frameCount - 1), m_in, m_info.frameCount - 1);
    m_speed = std::clamp(playback.value("speed").toDouble(1), 0.25, 4.);
    const auto loop = playback.value("loop").toString("loop");
    m_loop = QStringList{"loop", "once", "pingpong"}.contains(loop) ? loop : "loop";
    m_audioOffset = std::clamp(playback.value("audioOffsetMs").toInt(), -10000, 10000);
    m_zoom = std::clamp(view.value("zoom").toDouble(1), 0.1, 16.);
    m_panX = std::clamp(view.value("panX").toDouble(), -100000., 100000.);
    m_panY = std::clamp(view.value("panY").toDouble(), -100000., 100000.);
    m_rotation = (view.value("rotation").toInt() % 360 + 360) % 360;
    m_flipH = view.value("flipHorizontal").toBool();
    m_flipV = view.value("flipVertical").toBool();
    seek(obj.value("frame").toInt());
    emit viewChanged();
    return true;
}
void PlayerController::pause() {
    if (m_pendingInputSerial)
        tracePlayback("input.cancelled", m_pendingInputSerial, m_frame);
    m_pendingInputSerial = 0;
    const bool wasPlaying = m_playing;
    const bool wasScrubbing = m_scrubbing;
    m_scrubRequests.stop();
    m_scrubSettle.stop();
    m_scrubbing = false;
    m_playing = false;
    m_playingSeekSerial = 0;
    m_timer.stop();
    m_audio.stop();
    if (wasPlaying || wasScrubbing) {
        ++m_transportEpoch;
        requestFrame(m_frame);
    }
    emit playbackChanged();
}
void PlayerController::restartAudio() {
    m_audio.stop();
    if (m_playing && !m_scrubbing && !m_playingSeekSerial && m_direction > 0)
        m_audio.play(double(m_frame) / m_info.fps - m_audioOffset / 1000., m_speed, m_preferences.volume());
}
void PlayerController::resetClock() {
    m_anchor = m_frame;
    m_requestedFrame = m_frame;
    m_clock.restart();
    restartAudio();
}
void PlayerController::play(int direction) {
    if (!m_loaded)
        return;
    if (m_pendingInputSerial)
        tracePlayback("input.cancelled", m_pendingInputSerial, m_frame);
    m_pendingInputSerial = 0;
    if (m_playing)
        pause();
    m_scrubRequests.stop();
    m_scrubSettle.stop();
    m_scrubbing = false;
    m_direction = direction;
    if (m_frame < m_in || m_frame > m_out || (direction > 0 && m_frame == m_out) ||
        (direction < 0 && m_frame == m_in))
        seek(direction > 0 ? m_in : m_out);
    m_playing = true;
    ++m_transportEpoch;
    requestFrame(m_frame);
    m_timer.start();
    emit playbackChanged();
}
void PlayerController::tick() {
    if (!m_loaded || !m_playing || m_scrubbing || m_playingSeekSerial)
        return;
    const double elapsed = m_clock.elapsed() / 1000.;
    int next = m_anchor + int(std::floor(elapsed * m_info.fps * m_speed)) * m_direction;
    if (m_direction > 0 && m_audio.clockAvailable())
        next = int(std::floor((m_audio.seconds() + m_audioOffset / 1000.) * m_info.fps));
    // An output underrun or a change of clock must not send playback backwards.
    next = m_direction > 0 ? std::max(next, m_requestedFrame) : std::min(next, m_requestedFrame);
    if (next > m_out || next < m_in) {
        if (m_loop == "once") {
            pause();
            seek(m_direction > 0 ? m_out : m_in);
            return;
        }
        if (m_loop == "pingpong")
            m_direction = -m_direction;
        next = m_direction > 0 ? m_in : m_out;
        seek(next);
        emit playbackChanged();
        return;
    }
    if (next != m_requestedFrame)
        requestFrame(next, MediaWorker::RequestKind::Playback);
}
void PlayerController::requestFrame(int frame, MediaWorker::RequestKind kind, quint64 requestSerial) {
    m_worker.setPlaybackRange(m_in, m_out, m_playing && !m_scrubbing, m_loop == "loop");
    if (!requestSerial) {
        requestSerial = m_worker.reserveRequestSerial();
        tracePlayback("input", requestSerial, frame, int(kind));
    }
    m_requestedFrame = frame;
    if (m_playing && !m_scrubbing && kind == MediaWorker::RequestKind::Seek) {
        // Let the selected frame reach presentation before advancing the clock.
        m_playingSeekSerial = requestSerial;
        m_audio.stop();
    }
    m_worker.seek(frame, m_transportEpoch, m_playing && !m_scrubbing ? m_direction : m_scrubDirection, kind,
                  requestSerial);
}
void PlayerController::seek(int frame, bool withAudio) {
    seek(frame, withAudio, false);
}
void PlayerController::seekTimeline(int frame) {
    seek(frame, true, true);
}
void PlayerController::seekWithAudio(int frame) {
    if (!m_loaded)
        return;
    if (m_playing)
        pause();
    seek(frame);
    m_audio.scrub(double(m_frame) / m_info.fps - m_audioOffset / 1000.,
                  m_preferences.integer("scrubMilliseconds"), m_preferences.volume());
}
void PlayerController::seek(int frame, bool withAudio, bool preservePlayback) {
    if (!m_loaded)
        return;
    const auto inputTime = PlaybackTrace::global().timeUs();
    if (withAudio && m_playing && !preservePlayback)
        pause();
    const int value = std::clamp(frame, 0, m_info.frameCount - 1);
    const auto inputSerial = m_worker.reserveRequestSerial();
    tracePlayback("input", inputSerial, value,
                  int(withAudio ? MediaWorker::RequestKind::Preview : MediaWorker::RequestKind::Seek),
                  inputTime);
    if (withAudio && !m_playing && value == m_requestedFrame && value == m_presentedFrame) {
        tracePlayback("input.same", inputSerial, value);
        return;
    }
    if (value != m_requestedFrame)
        m_scrubDirection = value > m_requestedFrame ? 1 : -1;
    if (value != m_frame) {
        m_frame = value;
        emit positionChanged();
    }
    if (withAudio) {
        if (m_pendingInputSerial)
            tracePlayback("input.coalesced", m_pendingInputSerial, value);
        m_pendingInputSerial = 0;
        const bool firstPreview = !m_scrubbing;
        if (!m_scrubbing) {
            // Start one preview session, rather than cancelling the decoder at
            // every batch. The worker keeps only the latest pending target.
            m_scrubbing = true;
            m_playingSeekSerial = 0;
            ++m_transportEpoch;
            m_audio.stop();
        }
        m_requestedFrame = value;
        m_scrubSettle.start();
        if (firstPreview || m_worker.hasCachedFrame(m_generation, value)) {
            m_scrubRequests.stop();
            requestFrame(value, MediaWorker::RequestKind::Preview, inputSerial);
            return;
        }
        m_pendingInputSerial = inputSerial;
        if (!m_scrubRequests.isActive())
            m_scrubRequests.start();
        return;
    }
    m_scrubRequests.stop();
    m_scrubSettle.stop();
    m_scrubbing = false;
    if (m_pendingInputSerial)
        tracePlayback("input.cancelled", m_pendingInputSerial, m_frame);
    m_pendingInputSerial = 0;
    ++m_transportEpoch;
    requestFrame(value, MediaWorker::RequestKind::Seek, inputSerial);
}
void PlayerController::flushScrub() {
    if (m_loaded && m_scrubbing && m_pendingInputSerial) {
        const auto serial = std::exchange(m_pendingInputSerial, 0);
        requestFrame(m_frame, MediaWorker::RequestKind::Preview, serial);
    }
}
void PlayerController::finishScrub() {
    if (!m_loaded)
        return;
    m_scrubRequests.stop();
    m_scrubSettle.stop();
    m_scrubbing = false;
    if (m_pendingInputSerial)
        tracePlayback("input.coalesced", m_pendingInputSerial, m_frame);
    m_pendingInputSerial = 0;
    ++m_transportEpoch;
    requestFrame(m_frame);
    if (!m_playing)
        m_audio.scrub(double(m_frame) / m_info.fps - m_audioOffset / 1000.,
                      m_preferences.integer("scrubMilliseconds"), m_preferences.volume());
}
void PlayerController::setSpeed(double value) {
    if (!std::isfinite(value))
        return;
    m_speed = std::clamp(value, 0.25, 4.);
    if (m_playing)
        resetClock();
    emit playbackChanged();
}
void PlayerController::setLoopMode(const QString& mode) {
    if (!QStringList{"once", "loop", "pingpong"}.contains(mode))
        return;
    m_loop = mode;
    markDirty();
    emit playbackChanged();
}
void PlayerController::setAudioOffsetMs(int value) {
    m_audioOffset = std::clamp(value, -10000, 10000);
    if (m_playing)
        resetClock();
    markDirty();
    emit playbackChanged();
}
void PlayerController::setRange(int start, int end) {
    if (!m_loaded)
        return;
    m_in = std::clamp(start, 0, m_info.frameCount - 1);
    m_out = std::clamp(end, m_in, m_info.frameCount - 1);
    if (m_playing) {
        seek(std::clamp(m_frame, m_in, m_out));
    }
    markDirty();
    emit playbackChanged();
}
void PlayerController::resetRange() {
    setRange(0, m_info.frameCount - 1);
}
void PlayerController::activateBookmark(const QString& id) {
    const auto* b = m_bookmarks.find(id);
    if (!b)
        return;
    seekWithAudio(b->frame);
}
void PlayerController::addBookmark(const QString& color) {
    if (m_loaded)
        m_bookmarks.add(m_frame, color);
}
bool PlayerController::setBookmarkFrame(const QString& id, int frame) {
    return m_loaded && m_bookmarks.setFrame(id, frame, m_info.frameCount);
}
void PlayerController::setZoom(double value) {
    if (!std::isfinite(value))
        return;
    m_zoom = std::clamp(value, 0.1, 16.);
    markDirty();
    emit viewChanged();
}
void PlayerController::pan(double x, double y) {
    if (!std::isfinite(x) || !std::isfinite(y))
        return;
    m_panX += x;
    m_panY += y;
    markDirty();
    emit viewChanged();
}
void PlayerController::rotate(int delta) {
    m_rotation = (m_rotation + delta + 360) % 360;
    markDirty();
    emit viewChanged();
}
void PlayerController::flip(bool vertical) {
    if (vertical)
        m_flipV = !m_flipV;
    else
        m_flipH = !m_flipH;
    markDirty();
    emit viewChanged();
}
void PlayerController::resetView() {
    m_zoom = 1;
    m_panX = m_panY = 0;
    m_rotation = 0;
    m_flipH = m_flipV = false;
    markDirty();
    emit viewChanged();
}
double PlayerController::scrubSensitivity(bool fine, double distance) const {
    return m_preferences.integer(fine ? "fineScrubPixelsPerFrame" : "scrubPixelsPerFrame") *
           (1 + std::abs(distance) / 80.);
}
void PlayerController::execute(const QString& action) {
    if (action == "playPause") {
        if (m_playing)
            pause();
        else
            play(m_direction);
    } else if (action == "pause")
        pause();
    else if (action == "reverse")
        play(-1);
    else if (action == "forward")
        play(1);
    else if (action == "previousFrame")
        seekWithAudio(m_frame - 1);
    else if (action == "nextFrame")
        seekWithAudio(m_frame + 1);
    else if (action == "rangeStart")
        setRange(m_frame, std::max(m_frame, m_out));
    else if (action == "rangeEnd")
        setRange(std::min(m_in, m_frame), m_frame);
    else if (action == "previousBookmark")
        seekWithAudio(m_bookmarks.adjacentFrame(m_frame, false));
    else if (action == "nextBookmark")
        seekWithAudio(m_bookmarks.adjacentFrame(m_frame, true));
    else if (action == "resetView")
        resetView();
    else if (action == "flipHorizontal")
        flip(false);
    else if (action == "rotate")
        rotate(90);
}
} // namespace tfv
