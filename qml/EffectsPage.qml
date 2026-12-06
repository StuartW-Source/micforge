import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Effects rack: the processing chain (left to right) and the selected effect's controls.
ColumnLayout {
    id: root
    property var app
    spacing: Theme.sp3

    Flickable {
        Layout.fillWidth: true
        Layout.preferredHeight: 92
        contentWidth: strip.width
        contentHeight: height
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        flickableDirection: Flickable.HorizontalFlick
        ScrollBar.horizontal: ScrollBar { policy: ScrollBar.AsNeeded }

        Row {
            id: strip
            y: 4
            x: 4
            spacing: 0
            Repeater {
                model: app.visibleStages
                Row {
                    id: cell
                    spacing: 0
                    z: tile.Drag.active ? 100 : 0
                    readonly property bool movable: !!modelData.pos
                    // A slot that stays in place; the tile inside it can be dragged onto another movable slot.
                    Item {
                        width: tile.width
                        height: tile.height
                        DropArea {
                            anchors.fill: parent
                            enabled: cell.movable
                            keys: ["micforge-stage"]
                            onDropped: (drop) => app.moveStage(drop.source.stageId, app.movableIndex(modelData.id))
                            Rectangle {
                                anchors.fill: parent
                                radius: Theme.radius
                                color: "transparent"
                                border.color: modelData.accent
                                border.width: 2
                                visible: parent.containsDrag && parent.drag.source !== tile
                            }
                        }
                        ChainTile {
                            id: tile
                            readonly property string stageId: modelData.id
                            number: index + 1
                            title: modelData.title
                            accent: modelData.accent
                            enableParam: modelData.enable
                            selected: app.selected === modelData.id
                            status: app.stageStatus(modelData.id)
                            activity: app.stageActivity(modelData.id)
                            movable: cell.movable
                            fixedCore: !cell.movable && modelData.id !== "input" && modelData.id !== "output"
                            onClicked: app.selected = modelData.id
                            onMoveBy: (d) => app.moveStage(modelData.id, app.movableIndex(modelData.id) + d)
                            Drag.active: dragger.active
                            Drag.keys: ["micforge-stage"]
                            Drag.source: tile
                            Drag.hotSpot.x: width / 2
                            Drag.hotSpot.y: height / 2
                            opacity: dragger.active ? 0.85 : 1
                            DragHandler {
                                id: dragger
                                enabled: cell.movable
                                yAxis.enabled: false
                                onActiveChanged: {
                                    if (active) { app.selected = modelData.id; return }
                                    tile.Drag.drop()
                                    tile.x = 0
                                }
                            }
                        }
                    }
                    Item {
                        width: 18; height: 84
                        Text { anchors.centerIn: parent; text: "›"; color: Theme.textFaint; font.pixelSize: 20 }
                    }
                }
            }
            // Add effect: opens the Effect Library.
            Rectangle {
                id: addTile
                width: 120; height: 84; radius: Theme.radius
                color: addMouse.containsMouse ? Theme.cardHi : "transparent"
                border.color: Theme.border
                activeFocusOnTab: true
                Accessible.role: Accessible.Button
                Accessible.name: "Add effect"
                Keys.onSpacePressed: app.openLibrary()
                Keys.onReturnPressed: app.openLibrary()
                Column {
                    anchors.centerIn: parent
                    spacing: 2
                    Text { anchors.horizontalCenter: parent.horizontalCenter; text: "+"; color: Theme.textDim; font.pixelSize: 24 }
                    Text { anchors.horizontalCenter: parent.horizontalCenter; text: "Add effect"; color: Theme.textDim; font.pixelSize: Theme.fsBody }
                }
                MouseArea {
                    id: addMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: app.openLibrary()
                }
                FocusRing {}
            }
        }
    }

    // Moving the selected effect without a mouse, and what can move.
    RowLayout {
        Layout.fillWidth: true
        spacing: Theme.sp2
        readonly property bool movable: !!(app.selectedDef && app.selectedDef.pos)
        readonly property int at: movable ? app.movableIndex(app.selected) : -1
        PillButton {
            visible: parent.movable
            text: "◀ Earlier"
            enabled: parent.at > 0
            implicitHeight: Theme.controlHeightSm
            onClicked: app.moveStage(app.selected, parent.at - 1)
        }
        PillButton {
            visible: parent.movable
            text: "Later ▶"
            enabled: parent.at >= 0 && parent.at < app.movableCount() - 1
            implicitHeight: Theme.controlHeightSm
            onClicked: app.moveStage(app.selected, parent.at + 1)
        }
        Text {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textFaint
            font.pixelSize: Theme.fsSmall
            text: parent.movable
                  ? "Drag effects to change their order, or use these buttons (Ctrl+Left/Right on a focused tile). The core, Input to Voice Gate, always comes first and Output last."
                  : "The core, Input to Voice Gate, always runs first in this order so the gate hears your clean voice. Effects after it can be dragged into any order."
        }
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.fillHeight: true
        spacing: Theme.sp3

        Loader {
            id: detail
            Layout.fillWidth: true
            Layout.fillHeight: true
            source: app.selectedDef ? app.selectedDef.file : ""
        }
        Connections {
            target: detail.item
            ignoreUnknownSignals: true
            function onSetupRequested() { app.openSetup() }
            function onLearnRequested() { app.openLearn() }
        }

        // Always-visible levels, hidden on narrow windows (the Overview has them too).
        Rectangle {
            visible: root.width > 1000
            Layout.preferredWidth: 200
            Layout.fillHeight: true
            radius: Theme.radius
            color: Theme.card
            border.color: Theme.border

            ColumnLayout {
                anchors { fill: parent; margins: Theme.sp4 }
                spacing: Theme.sp3
                Text { text: "Live"; color: Theme.text; font.pixelSize: Theme.fsTitle; font.weight: Font.Bold }
                RowLayout {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    spacing: 6
                    LevelMeter { Layout.fillHeight: true; Layout.fillWidth: true; level: controller.inPeak; label: "MIC IN"; accent: Theme.input }
                    LevelMeter { Layout.fillHeight: true; Layout.fillWidth: true; showScale: false; level: controller.outPeak; label: "TO APPS"; accent: Theme.output }
                }
                GateLight { Layout.fillWidth: true; app: root.app }
                Rectangle {
                    Layout.fillWidth: true
                    implicitHeight: 40
                    radius: Theme.radiusSm + 4
                    color: controller.virtualMicInUse ? Theme.alpha(Theme.output, 0.15) : Theme.well
                    border.color: controller.virtualMicInUse ? Theme.output : Theme.border
                    Text {
                        anchors.centerIn: parent
                        text: controller.virtualMicInUse ? "ON AIR" : "No app connected"
                        color: controller.virtualMicInUse ? Theme.output : Theme.textFaint
                        font.pixelSize: Theme.fsBody; font.weight: Font.Bold
                    }
                }
            }
        }
    }
}
