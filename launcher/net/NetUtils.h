// SPDX-License-Identifier: GPL-3.0-only
/*
 * Prism Launcher - Minecraft Launcher
 * Copyright (c) 2022 Sefa Eyeoglu <contact@scrumplex.net>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 3.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

#include <QNetworkReply>
#include <QSet>

#include "tasks/Task.h"

namespace Net {
inline bool isApplicationError(QNetworkReply::NetworkError x)
{
    // Mainly taken from https://github.com/qt/qtbase/blob/dev/src/network/access/qhttpthreaddelegate.cpp
    static QSet<QNetworkReply::NetworkError> errors = { QNetworkReply::ProtocolInvalidOperationError,
                                                        QNetworkReply::AuthenticationRequiredError,
                                                        QNetworkReply::ContentAccessDenied,
                                                        QNetworkReply::ContentNotFoundError,
                                                        QNetworkReply::ContentOperationNotPermittedError,
                                                        QNetworkReply::ProxyAuthenticationRequiredError,
                                                        QNetworkReply::ContentConflictError,
                                                        QNetworkReply::ContentGoneError,
                                                        QNetworkReply::InternalServerError,
                                                        QNetworkReply::OperationNotImplementedError,
                                                        QNetworkReply::ServiceUnavailableError,
                                                        QNetworkReply::UnknownServerError,
                                                        QNetworkReply::UnknownContentError };
    return errors.contains(x);
}

// 500 class errors, see https://developer.mozilla.org/en-US/docs/Web/HTTP/Reference/Status/500
// microsoft may send these error codes when services (auth) are down.
// We treat this as a reason to launch in offline mode.
inline bool isServerError(QNetworkReply::NetworkError x)
{
    static QSet<QNetworkReply::NetworkError> errors = { QNetworkReply::InternalServerError,
                                                        // The 403 (ContentAccessDenied) error shows up when xbox servers block our IP from fetching-This will allow us to fallback to offline mode during game start.
                                                        QNetworkReply::ContentAccessDenied,
                                                        QNetworkReply::OperationNotImplementedError,
                                                        QNetworkReply::ServiceUnavailableError,     // 503 | seen in logs in 2026
                                                        //QNetworkReply::GatewayTimeoutError,       // 504 | seen in logs in 2024
                                                        // Qt doesn't have it mapped. Unknown covers it
                                                        QNetworkReply::UnknownServerError };
    return errors.contains(x);
}

inline Task::NetworkFailure classifyError(QNetworkReply::NetworkError error)
{
    switch (error) {
        case QNetworkReply::NoError:
            return Task::NetworkFailure::None;
        // errors that are usually associated with the lack of internet
        case QNetworkReply::HostNotFoundError:
        case QNetworkReply::NetworkSessionFailedError:
        case QNetworkReply::TemporaryNetworkFailureError:
            return Task::NetworkFailure::Offline;
        default:
            break;
    }
    // See the documentation of QNetworkReply::NetworkError: 1-99 are problems with the connection (timeouts are reported as
    // OperationCanceledError), 101-199 with the proxy, and 401-499 with the server. Everything else depends on what was requested.
    if (error < QNetworkReply::ContentAccessDenied || error >= QNetworkReply::InternalServerError) {
        return Task::NetworkFailure::Connection;
    }
    return Task::NetworkFailure::None;
}
}  // namespace Net
