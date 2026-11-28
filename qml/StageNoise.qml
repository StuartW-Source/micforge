import QtQuick
import QtQuick.Layouts

StagePanel {
    id: root
    title: "AI Noise Removal"
    accent: Theme.noise
    enableParam: "noiseOn"
    effectName: "noise"
    visualWidth: 220
    summary: "A small neural network (RNNoise) that removes steady background noise (PC fans, keyboard, hum, traffic) while you talk. It can't remove other people's voices, because that's speech too. The Voice Gate handles that."
    help: "It runs before everything else, so the gate and compressor get a cleaner signal. It adds 10 ms of delay. At 100% it can sound slightly processed; 60–80% keeps more natural detail."

    property real vad: 0
    Connections {
        target: controller
        function onMetersChanged() { root.vad = Math.max(controller.noiseVad, root.vad - 0.04) }
    }

    // Shown when the optional rnnoise library isn't installed (MicForge still runs; this stage passes audio through).
    Rectangle {
        visible: !controller.noiseRemovalAvailable
        Layout.fillWidth: true
        Layout.columnSpan: root.columns
        implicitHeight: unavailText.implicitHeight + 20
        radius: 8
        color: Theme.alpha(Theme.warn, 0.10)
        border.color: Theme.alpha(Theme.warn, 0.45)
        Text {
            id: unavailText
            anchors { fill: parent; margins: 10 }
            wrapMode: Text.WordWrap
            color: Theme.text; font.pixelSize: 12
            text: "AI Noise Removal isn't available: the “rnnoise” package isn't installed, so this effect currently lets your audio through unchanged. Install it (sudo pacman -S rnnoise) and restart MicForge."
        }
    }

    visual: ColumnLayout {
        anchors.fill: parent
        spacing: 10
        Text { text: "Voice detected"; color: Theme.textDim; font.pixelSize: 12 }
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 18
            radius: 9
            color: Theme.track
            Rectangle {
                height: parent.height; radius: 9
                width: parent.width * root.vad
                color: Theme.noise
                Behavior on width { NumberAnimation { duration: 60 } }
            }
        }
        Text {
            text: Math.round(root.vad * 100) + "%"
            color: Theme.text
            font.pixelSize: 28; font.weight: Font.Bold; font.family: Theme.mono
        }
        Text {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textFaint
            font.pixelSize: 11
            text: "How sure the AI is that someone is speaking. It should jump up when anyone talks and drop near 0 in silence."
        }
        Item { Layout.fillHeight: true }
    }

    ParamSlider {
        paramKey: "noiseAmount"; label: "Strength"; from: 0; to: 100; stepSize: 1
        accent: Theme.noise
        format: (v) => Math.round(v) + " %"
        help: "How much of the cleaned signal you hear. 100% = fully cleaned. Lower blends some of the original back in for a more natural sound."
    }
    RowLayout {
        Layout.fillWidth: true
        Layout.columnSpan: root.columns
        spacing: 10
        ToggleSwitch { paramKey: "noiseKeepConsonants"; accent: Theme.noise; label: "Keep s, sh and f sounds" }
        Text { text: "Keep s, sh and f sounds"; color: Theme.text; font.pixelSize: Theme.fsBody }
        HelpButton { text: "The AI tends to treat hissing sounds inside words (s, sh, f) as noise and turn them down. With this on, while you're talking, a hiss well above the room is let through untouched; the room noise underneath it is too quiet to hear." }
    }
}
