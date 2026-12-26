// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Layouts
import stream.sugo.app

/**
 * A row of a FormSection: the title and a description on the left, the control on the right, or
 * under the text when it would leave the text too little room.
 */
Item {
    id: row

    property string title
    property string description
    /// No line above it (the first row of a section).
    property bool first: false
    /// The title as a heading (the first row of a section that explains the others).
    property bool emphasized: false
    /// Disabled, the whole text fades; else only the title turns subtle.
    property bool fadeWhenDisabled: false
    /// Every text `description` can show, when it changes with a state: the row keeps the
    /// height of the tallest, so nothing moves when the description changes.
    property var descriptionVariants: []
    /// The height of the description shown, and the room the row keeps for its variants
    /// (smoke checks: both follow the text at once, while the layout catches up later).
    readonly property real descriptionHeight: descriptionText.implicitHeight
    readonly property real descriptionRoom: descriptionText.reservedHeight
    /// The control sits beside the text (else under it).
    readonly property bool sideBySide: controlHolder.children.length > 0
        && width - controlHolder.implicitWidth - layout.columnSpacing >= Theme.settingsRowTextMinWidth
    default property alias control: controlHolder.data

    Layout.fillWidth: true
    implicitHeight: Math.max(Theme.settingsRowMinHeight, layout.implicitHeight + Theme.settingsRowPaddingY * 2)
    Accessible.role: Accessible.Grouping
    Accessible.name: title

    // The line above the row, across the whole card.
    Rectangle {
        visible: !row.first
        x: -Theme.settingsRowPaddingX
        width: parent.width + Theme.settingsRowPaddingX * 2
        height: Theme.hairline
        color: Theme.border
    }

    GridLayout {
        id: layout
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        columns: row.sideBySide ? 2 : 1
        columnSpacing: Theme.spaceXl
        rowSpacing: Theme.spaceMd

        ColumnLayout {
            Layout.fillWidth: true
            Layout.preferredWidth: 0
            // With variants, as tall as the title and the tallest of them; the text shown sits in
            // the middle of that room, in line with the control. The two fillers make three gaps,
            // all counted, or the tallest text would push the row taller.
            Layout.minimumHeight: row.descriptionVariants.length > 0
                                  ? titleText.implicitHeight + descriptionText.reservedHeight + spacing * 3 : 0
            spacing: Theme.hairline
            opacity: row.enabled || !row.fadeWhenDisabled ? 1 : 0.5
            Item { visible: row.descriptionVariants.length > 0; Layout.fillHeight: true }
            Text {
                id: titleText
                visible: row.title.length > 0
                text: row.title
                color: row.enabled || row.fadeWhenDisabled ? Theme.foreground : Theme.subtle
                font.pixelSize: row.emphasized ? Theme.fontTitle : Theme.fontBody
                font.weight: row.emphasized ? Font.DemiBold : Font.Normal
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            Text {
                id: descriptionText
                visible: row.description.length > 0
                text: row.description
                color: Theme.muted
                font.pixelSize: Theme.fontCaption
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
                readonly property real reservedHeight: {
                    let height = 0;
                    for (let i = 0; i < descriptionMeasures.count; ++i) {
                        const measure = descriptionMeasures.itemAt(i);
                        if (measure) {
                            height = Math.max(height, measure.implicitHeight);
                        }
                    }
                    return height;
                }

                // The variants, never shown: their heights at this width.
                Repeater {
                    id: descriptionMeasures
                    model: row.descriptionVariants
                    delegate: Text {
                        required property string modelData
                        visible: false
                        width: descriptionText.width
                        text: modelData
                        font: descriptionText.font
                        wrapMode: Text.WordWrap
                    }
                }
            }
            Item { visible: row.descriptionVariants.length > 0; Layout.fillHeight: true }
        }
        RowLayout {
            id: controlHolder
            // A row of text only leaves the text the whole width.
            visible: children.length > 0
            Layout.alignment: row.sideBySide ? (Qt.AlignRight | Qt.AlignVCenter) : Qt.AlignLeft
            Layout.fillWidth: !row.sideBySide
            spacing: Theme.spaceSm
        }
    }
}
