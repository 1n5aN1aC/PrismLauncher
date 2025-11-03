// SPDX-License-Identifier: GPL-3.0-only AND Apache-2.0
/*
 *  ApocalypseMC - Minecraft Launcher
 *  Copyright (c) 2024 TheKodeToad <TheKodeToad@proton.me>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, version 3.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * This file incorporates work covered by the following copyright and
 * permission notice:
 *
 *      Copyright 2025 ApocalypseMC Contributors
 *
 *      Licensed under the GPL-3.0-only (see LICENSE file).
 */

#pragma once

#include <QDebug>
#include <QString>
#include <exception>

class Exception : public std::exception {
   public:
    Exception(const QString& message) : std::exception(), m_message(message.toUtf8()) { qCritical() << "Exception:" << message; }
    Exception(const Exception& other) : std::exception(), m_message(other.m_message) {}
    virtual ~Exception() noexcept {}
    const char* what() const noexcept { return m_message.constData(); }
    QString cause() const { return QString::fromUtf8(m_message); }

   private:
    QByteArray m_message;
};
