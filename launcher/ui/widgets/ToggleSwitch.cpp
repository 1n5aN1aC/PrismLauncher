// SPDX-License-Identifier: GPL-3.0-only
/*
 *  Prism Launcher - Minecraft Launcher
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
 */

#include "ToggleSwitch.h"

#include <QFontMetrics>
#include <QPainter>
#include <QStyle>
#include <QStyleOptionFocusRect>

ToggleSwitch::ToggleSwitch(QWidget* parent) : QAbstractButton(parent)
{
    setCheckable(true);
    setFocusPolicy(Qt::StrongFocus);
    setCursor(Qt::PointingHandCursor);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);

    m_animation = new QPropertyAnimation(this, "thumbPosition", this);
    m_animation->setDuration(120);
    m_animation->setEasingCurve(QEasingCurve::InOutQuad);
}

ToggleSwitch::ToggleSwitch(const QString& text, QWidget* parent) : ToggleSwitch(parent)
{
    setText(text);
}

QSize ToggleSwitch::sizeHint() const
{
    const QFontMetrics fm(font());
    const int textWidth = text().isEmpty() ? 0 : (fm.horizontalAdvance(text()) + kSpacing);
    const int contentHeight = qMax(kTrackHeight, fm.height());
    return { kHorizontalPadding * 2 + kTrackWidth + textWidth, kVerticalPadding * 2 + contentHeight };
}

QSize ToggleSwitch::minimumSizeHint() const
{
    return sizeHint();
}

void ToggleSwitch::setThumbPosition(qreal pos)
{
    if (qFuzzyCompare(m_thumbPosition, pos)) {
        return;
    }
    m_thumbPosition = pos;
    update();
}

bool ToggleSwitch::hitButton(const QPoint& pos) const
{
    return rect().contains(pos);
}

void ToggleSwitch::checkStateSet()
{
    QAbstractButton::checkStateSet();
    animateToState(isChecked());
}

void ToggleSwitch::nextCheckState()
{
    QAbstractButton::nextCheckState();
    animateToState(isChecked());
}

void ToggleSwitch::animateToState(bool checked)
{
    const qreal target = checked ? 1.0 : 0.0;
    if (!isVisible()) {
        m_animation->stop();
        setThumbPosition(target);
        return;
    }
    m_animation->stop();
    m_animation->setStartValue(m_thumbPosition);
    m_animation->setEndValue(target);
    m_animation->start();
}

void ToggleSwitch::paintEvent(QPaintEvent* /*event*/)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const QPalette& pal = palette();
    const QPalette::ColorGroup group = isEnabled() ? QPalette::Active : QPalette::Disabled;
    const bool rtl = layoutDirection() == Qt::RightToLeft;

    const int trackY = (height() - kTrackHeight) / 2;
    const int trackX = rtl ? (width() - kHorizontalPadding - kTrackWidth) : kHorizontalPadding;
    const QRectF trackRect(trackX, trackY, kTrackWidth, kTrackHeight);
    const qreal radius = kTrackHeight / 2.0;

    // Blend track color between off and on states
    const QColor offColor = pal.color(group, QPalette::Mid);
    const QColor onColor = pal.color(group, QPalette::Highlight);
    auto lerp = [](int a, int b, qreal t) { return qRound(a + (b - a) * t); };
    const QColor trackColor(lerp(offColor.red(), onColor.red(), m_thumbPosition),
                            lerp(offColor.green(), onColor.green(), m_thumbPosition),
                            lerp(offColor.blue(), onColor.blue(), m_thumbPosition));

    p.setPen(Qt::NoPen);
    p.setBrush(trackColor);
    p.drawRoundedRect(trackRect, radius, radius);

    // Subtle border for contrast on light/dark themes
    QColor borderColor = pal.color(group, QPalette::Dark);
    borderColor.setAlpha(90);
    p.setPen(QPen(borderColor, 1.0));
    p.setBrush(Qt::NoBrush);
    p.drawRoundedRect(trackRect.adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);

    // Circular thumb
    const qreal thumbDiameter = kTrackHeight - 2 * kThumbMargin;
    const qreal minThumbX = trackRect.left() + kThumbMargin;
    const qreal maxThumbX = trackRect.right() - kThumbMargin - thumbDiameter;
    const qreal effectivePos = rtl ? (1.0 - m_thumbPosition) : m_thumbPosition;
    const qreal thumbX = minThumbX + (maxThumbX - minThumbX) * effectivePos;
    const QRectF thumbRect(thumbX, trackRect.top() + kThumbMargin, thumbDiameter, thumbDiameter);

    const QColor thumbColor = isChecked() ? pal.color(group, QPalette::HighlightedText) : pal.color(group, QPalette::Base);
    p.setPen(Qt::NoPen);
    p.setBrush(thumbColor);
    p.drawEllipse(thumbRect);

    // Label text
    if (!text().isEmpty()) {
        p.setPen(pal.color(group, QPalette::WindowText));
        const QRect textRect = rtl ? QRect(kHorizontalPadding, 0, trackX - kSpacing - kHorizontalPadding, height())
                                   : QRect(trackX + kTrackWidth + kSpacing, 0, width() - (trackX + kTrackWidth + kSpacing) - kHorizontalPadding,
                                           height());
        p.drawText(textRect, Qt::AlignVCenter | (rtl ? Qt::AlignRight : Qt::AlignLeft), text());
    }

    if (hasFocus()) {
        QStyleOptionFocusRect opt;
        opt.initFrom(this);
        opt.rect = rect();
        style()->drawPrimitive(QStyle::PE_FrameFocusRect, &opt, &p, this);
    }
}
