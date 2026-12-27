// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QList>
#include <QString>

#include "HttpTestServer.h"

/**
 * A local HTTP server that answers every request with a redirect (`status`, 307 by default) to
 * `target` + the request's path, and logs what it was sent. Another port of 127.0.0.1 is
 * another origin, so a redirect to a second server stands for one to another host.
 *
 * Requests whose path starts with a prefix in `answers` get that answer instead (200 and its
 * body), so a test can let a sign-in through or end a redirect to this server itself.
 */
class RedirectServer : public HttpTestServer
{
public:
    struct Answer {
        QByteArray pathPrefix;
        int status = 200;
        QByteArray body;
    };

    int status = 307;
    QString target; ///< Base of the Location header; the request's path is appended.
    QList<Answer> answers;
    QList<Request> requests;

    /// Whether any logged request carried `needle` in a header value or in its body.
    bool sawAnywhere(const QByteArray &needle) const
    {
        for (const Request &r : requests) {
            if (r.body.contains(needle)) {
                return true;
            }
            for (const QByteArray &value : r.headers) {
                if (value.contains(needle)) {
                    return true;
                }
            }
        }
        return false;
    }

private:
    void handle(QTcpSocket *s, const Request &req) override
    {
        requests.append(req);
        for (const Answer &a : std::as_const(answers)) {
            if (req.path.startsWith(a.pathPrefix)) {
                send(s, a.status, a.body.isEmpty() ? Headers{} : Headers{{"Content-Type", "application/json"}}, a.body);
                return;
            }
        }
        send(s, status, {{"Location", target.toUtf8() + req.path}});
    }
};
