#pragma once

#include <QLocalServer>
#include <QLockFile>
#include <QUrl>

namespace tfv {
class OpenHandoff final : public QObject {
    Q_OBJECT

  public:
    enum class Result { Listening, Forwarded, Unavailable };
    OpenHandoff();
    Result start(const QUrl& source);

  signals:
    void requested(const QUrl& source);

  private:
    QString m_name;
    QLockFile m_lock;
    QLocalServer m_server;
};
} // namespace tfv
