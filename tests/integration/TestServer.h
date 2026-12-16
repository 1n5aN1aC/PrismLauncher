// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QByteArray>
#include <QHash>
#include <QPointer>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <utility>

/// Minimal HTTP server so that the tests never depend on the Internet.
class TestServer : public QTcpServer {
    Q_OBJECT
   public:
    struct Response {
        int status = 200;
        QByteArray body;
        bool hang = false;  //!< accept the request, but never answer
    };

    TestServer()
    {
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (auto* socket = nextPendingConnection()) {
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, this, [this, socket] { handle(socket); });
            }
        });
        listen(QHostAddress::LocalHost);
    }

    QString url(const QString& path = {}) const { return QString("http://127.0.0.1:%1/%2").arg(serverPort()).arg(path); }
    void set(const QString& path, const QByteArray& body) { m_responses["/" + path] = Response{ .body = body }; }
    void set(const QString& path, const Response& response) { m_responses["/" + path] = response; }
    void reset()
    {
        m_responses.clear();
        requests.clear();
        m_pending.clear();
    }

    /// Answers the requests which are hanging
    void answerPending(const Response& response)
    {
        for (const auto& socket : std::exchange(m_pending, {})) {
            if (socket) {
                answer(socket, response);
            }
        }
    }

    QStringList requests;

   private:
    void handle(QTcpSocket* socket)
    {
        auto buffer = socket->property("buffer").toByteArray() + socket->readAll();
        if (!buffer.contains("\r\n\r\n")) {
            socket->setProperty("buffer", buffer);
            return;
        }
        socket->setProperty("buffer", QByteArray());
        // we are also the proxy, so that requests to any other server end up here instead of on the Internet
        QString path = QString::fromUtf8(buffer.split(' ').value(1));
        if (path.startsWith(url())) {
            path.remove(0, url().size() - 1);
        }
        requests << path;
        const auto response = m_responses.value(path, Response{ .status = 404, .body = "not found" });
        if (response.hang) {
            m_pending.append(socket);
            return;
        }
        answer(socket, response);
    }

    static void answer(QTcpSocket* socket, const Response& response)
    {
        socket->write("HTTP/1.1 " + QByteArray::number(response.status) + " Test\r\nConnection: close\r\nContent-Length: " +
                      QByteArray::number(response.body.size()) + "\r\n\r\n" + response.body);
        socket->disconnectFromHost();
    }

    QHash<QString, Response> m_responses;
    QList<QPointer<QTcpSocket>> m_pending;
};
