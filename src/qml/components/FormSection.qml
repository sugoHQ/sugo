// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Layouts
import stream.sugo.app

/// A group of settings: a small heading over its rows in one card.
ColumnLayout {
    id: section

    property string title
    default property alias rows: rowColumn.data

    Layout.fillWidth: true
    Layout.topMargin: section.title.length > 0 ? Theme.spaceLg : 0
    spacing: Theme.spaceSm

    Text {
        visible: section.title.length > 0
        text: section.title
        color: Theme.muted
        font.pixelSize: Theme.fontCaption
        font.weight: Font.Medium
        elide: Text.ElideRight
        Layout.fillWidth: true
    }
    Rectangle {
        Layout.fillWidth: true
        implicitHeight: rowColumn.implicitHeight
        radius: Theme.radiusLg
        color: Theme.card
        border.width: Theme.hairline
        border.color: Theme.border

        ColumnLayout {
            id: rowColumn
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: Theme.settingsRowPaddingX
            anchors.rightMargin: Theme.settingsRowPaddingX
            spacing: 0
        }
    }
}
