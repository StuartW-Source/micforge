import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// A new MicForge version: what's new, and how to get it (install it here on Windows; a command on Linux).
Popup {
    id: root
    modal: true
    anchors.centerIn: Overlay.overlay
    width: Math.min(720, parent ? parent.width - 60 : 720)
    height: Math.min(620, parent ? parent.height - 60 : 620)
    padding: 28
    background: Rectangle { color: Theme.panel; radius: 18; border.color: Theme.border }
    Overlay.modal: Rectangle { color: Theme.scrim }

    readonly property bool busy: updater.state === "downloading" || updater.state === "installing"

    contentItem: ColumnLayout {
        spacing: Theme.sp4
        RowLayout {
            Layout.fillWidth: true
            ColumnLayout {
                spacing: 2
                Text {
                    text: updater.latestVersion !== "" ? "MicForge " + updater.latestVersion : "MicForge updates"
                    color: Theme.text; font.pixelSize: Theme.fsDisplay; font.weight: Font.Bold
                }
                Text { text: "You have " + updater.currentVersion; color: Theme.textDim; font.pixelSize: Theme.fsBodyLg }
            }
            Item { Layout.fillWidth: true }
            PillButton { text: "Close"; enabled: updater.state !== "installing"; onClicked: root.close() }
        }

        // Release notes (Markdown from the GitHub release).
        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            radius: Theme.radius
            color: Theme.card
            border.color: Theme.border
            Flickable {
                id: flick
                anchors.fill: parent
                anchors.margins: Theme.sp4
                contentHeight: notesText.implicitHeight
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
                Text {
                    id: notesText
                    width: flick.width - 12
                    text: updater.notes !== "" ? updater.notes : "No release notes."
                    textFormat: Text.MarkdownText
                    wrapMode: Text.WordWrap
                    color: Theme.text
                    linkColor: Theme.input
                    font.pixelSize: Theme.fsBodyLg
                    onLinkActivated: (url) => Qt.openUrlExternally(url)
                }
            }
        }

        // Progress while downloading.
        ColumnLayout {
            visible: root.busy
            Layout.fillWidth: true
            spacing: Theme.sp1
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: 8
                radius: 4
                color: Theme.track
                Rectangle { width: parent.width * Math.max(0, Math.min(1, updater.progress)); height: parent.height; radius: 4; color: Theme.input }
            }
        }

        Text {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: updater.message !== "" && updater.state !== "available" ? updater.message : updater.howToUpdate
            color: updater.state === "error" ? Theme.danger : Theme.textDim
            font.pixelSize: Theme.fsBody
        }
        // Linux (package manager): the command, ready to copy.
        RowLayout {
            visible: updater.updateCommand !== ""
            Layout.fillWidth: true
            spacing: Theme.sp2
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: Theme.controlHeight
                radius: Theme.radiusSm
                color: Theme.well
                border.color: Theme.border
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    x: Theme.sp3
                    text: updater.updateCommand
                    color: Theme.text
                    font.family: Theme.mono
                    font.pixelSize: Theme.fsBodyLg
                }
            }
            PillButton { text: "Copy"; onClicked: updater.copyCommand() }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.sp2
            PillButton { text: "Release page"; onClicked: updater.openReleasePage() }
            PillButton {
                visible: updater.latestVersion !== "" && !root.busy && updater.state !== "ready"
                text: "Skip this version"
                onClicked: { updater.skipThisVersion(); root.close() }
            }
            Item { Layout.fillWidth: true }
            PillButton {
                visible: updater.canInstall && (updater.state === "available" || updater.state === "error")
                primary: true
                text: "Download and install"
                onClicked: updater.download()
            }
            PillButton {
                visible: updater.canInstall && updater.state === "ready"
                primary: true
                text: "Restart and install"
                onClicked: updater.install()
            }
        }
    }
}
