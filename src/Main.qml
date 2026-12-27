import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import Tailview

ApplicationWindow {
    id: win
    width: 960
    height: 640
    // Small enough for a wide picture's shape, and always the same: when the
    // least grows past what a tile gives the window, or changes in two steps,
    // Qt makes the window larger than its tile.
    minimumWidth: 320
    minimumHeight: 180
    visible: true
    // The mark in front says that this computer has its shortcuts back. It is
    // never translated: what remaps keys here can go by it (README.md).
    title: watching && backend.displayName !== ""
           ? (streaming && !remoteInput.capturing ? "⌂ " : "") + backend.hostName + " · " + backend.displayName : "Tailview"
    color: watching ? "black" : theme.background

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.background: theme.background
    Material.foreground: theme.foreground

    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    readonly property bool watching: backend.state !== "idle"
    readonly property bool streaming: backend.state === "streaming"
    // The list's single keys, off while a dialog or the remote screen has them.
    readonly property bool listKeys: !watching && !help.opened && !adding.opened && !phone.opened
    property bool showStats: false

    // Where the picture goes: this window's pixels at its own scale, and the
    // refresh rate and pixels of the screen it is on. A screen the host
    // makes for it takes that shape.
    function viewer() {
        const ratio = win.devicePixelRatio
        return {
            width: Math.round(win.width * ratio),
            height: Math.round(win.height * ratio),
            scale: ratio,
            refreshRate: Screen.refreshRate,
            screenWidth: Math.round(Screen.width * ratio),
            screenHeight: Math.round(Screen.height * ratio)
        }
    }
    readonly property string viewerShape: [Math.round(width * devicePixelRatio), Math.round(height * devicePixelRatio),
                                           devicePixelRatio, Screen.refreshRate].join(" ")
    // A screen made for this window follows it as it changes.
    onViewerShapeChanged: if (watching && backend.madeScreen) backend.fitScreen(viewer())

    function connectCurrent() {
        if (list.currentIndex < 0)
            return
        backend.connectTo(list.currentIndex, viewer())
    }

    // The window takes the picture's shape when it floats (WindowFit); a
    // screen made for the window has its shape already.
    function fitToPicture() {
        if (!streaming || backend.madeScreen || picture.sourceSize.width <= 0 || picture.sourceSize.height <= 0)
            return
        windowFit.fit(win, picture.sourceSize)
    }

    function toast(text) {
        toastLabel.text = text
        toastBox.opacity = 1
        toastTimer.restart()
    }

    // What the shortcuts here are, a line each; one turned off has none.
    function shortcutLines() {
        const keys = remoteInput.shortcuts
        const lines = []
        if (backend.android)
            lines.push(qsTr("Right click goes back, middle click goes home"))
        if (keys.shortcutsHere !== "" && !backend.android)
            lines.push(qsTr("%1 gives this computer its shortcuts back").arg(keys.shortcutsHere))
        if (keys.fullScreen !== "" && !backend.android)
            lines.push(qsTr("%1 fills the screen").arg(keys.fullScreen))
        if (keys.disconnect !== "")
            lines.push(qsTr("%1 disconnects").arg(keys.disconnect))
        if (keys.numbers !== "" && !backend.android)
            lines.push(qsTr("%1 shows the numbers").arg(keys.numbers))
        if (keys.sound !== "" && backend.sound === "here")
            lines.push(qsTr("%1 leaves the sound to %2").arg(keys.sound).arg(backend.hostName))
        else if (keys.sound !== "" && backend.sound === "there")
            lines.push(qsTr("%1 plays the sound here").arg(keys.sound))
        return lines.join("\n")
    }

    // What the chip over the picture says while the link has trouble.
    function linkText() {
        const host = backend.hostName
        switch (backend.link) {
        case "stalled": return qsTr("No answer from %1 for %2 s").arg(host).arg(backend.linkSeconds)
        case "resizing": return qsTr("%1 is resizing the screen…").arg(host)
        case "pictureLost": return qsTr("The picture from %1 got lost; asking for a new one").arg(host)
        case "locked": return qsTr("%1 is locked").arg(host)
        case "asleep": return qsTr("The screen on %1 is asleep").arg(host)
        case "slow": return qsTr("The connection to %1 is slow").arg(host)
        case "keysElsewhere": return qsTr("What you type goes to another screen on %1; click here to type on this one").arg(host)
        }
        return ""
    }

    // For the log, should the window be what went wrong.
    onVisibilityChanged: if (watching) backend.note("Window " + ["hidden", "shown", "windowed", "minimized", "maximized", "full screen"][win.visibility])
    onActiveChanged: {
        if (!watching)
            return
        backend.note(active ? "Window has the keyboard" : "Window lost the keyboard")
        backend.setTyping(active)
    }

    onWatchingChanged: {
        if (!watching) {
            if (visibility === Window.FullScreen)
                showNormal()
            showStats = false
            toastBox.opacity = 0
            list.forceActiveFocus()
        }
    }
    onStreamingChanged: {
        if (streaming) {
            backend.setTyping(active)
            fitToPicture()
            remoteInput.forceActiveFocus()
            toast(shortcutLines())
        }
    }

    Shortcut { sequence: "?"; enabled: !win.watching && !adding.opened && !phone.opened; onActivated: help.opened ? help.close() : help.open() }
    Shortcut { sequence: "Q"; enabled: win.listKeys; onActivated: Qt.quit() }
    Shortcut { sequence: "A"; enabled: win.listKeys; onActivated: adding.open() }
    Shortcut { sequence: "R"; enabled: win.listKeys; onActivated: backend.refresh() }
    // Space is the main action, as in every Omarchy app: watch the display.
    Shortcut { sequence: "Return"; enabled: win.listKeys; onActivated: win.connectCurrent() }
    Shortcut { sequences: ["Enter", "Space"]; enabled: win.listKeys; onActivated: win.connectCurrent() }
    Shortcut {
        sequences: ["Delete", "Backspace"]
        enabled: win.listKeys && list.currentItem !== null && list.currentItem.manual
        onActivated: backend.removeHost(list.currentIndex)
    }
    // Until the picture comes the keys are still the window's.
    Shortcut { sequence: "Escape"; enabled: win.watching && !win.streaming; onActivated: backend.stop() }

    // Turns while something is awaited, and is gone after. One that is only
    // hidden while it turns has the window drawn again at every refresh of the
    // screen from then on, and the window's thread, with the keys, wait for it.
    component Spinner: Loader {
        id: spinner
        property real size: 60
        property real padding: 6
        visible: active
        sourceComponent: BusyIndicator {
            implicitWidth: spinner.size
            implicitHeight: spinner.size
            padding: spinner.padding
        }
    }

    // A dialog's main button. Material draws its own with a shader, for the
    // shadow, and where the CPU draws the window there is none, so all that
    // showed was the caption. It also colors that by its own rule, so it
    // can't read on every accent.
    component MainButton: Button {
        id: main
        background: Rectangle {
            implicitWidth: 64
            implicitHeight: main.Material.buttonHeight
            radius: theme.radius
            color: !main.enabled ? theme.colors.selection : main.down ? Qt.darker(theme.accent, 1.2)
                   : main.hovered || main.visualFocus ? Qt.lighter(theme.accent, 1.15) : theme.accent
        }
        contentItem: Label {
            text: main.text
            font: main.font
            opacity: main.enabled ? 1 : 0.5
            color: main.enabled ? theme.accentForeground : theme.foreground
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }

    // What goes over the picture. When the picture is on a surface over the
    // window, this goes in a small window over that one, which takes no input.
    component Above: Item {
        id: above
        property bool lifted
        property bool shown
        default property alias content: held.data
        readonly property Item place: loader.item ? loader.item.window.contentItem : above
        visible: shown

        Item {
            id: held
            parent: above.place
            anchors.fill: parent
        }
        Loader {
            id: loader
            anchors.fill: parent
            active: above.lifted && above.shown
            sourceComponent: WindowContainer {
                window: Window {
                    flags: Qt.FramelessWindowHint | Qt.WindowTransparentForInput | Qt.WindowDoesNotAcceptFocus
                    color: "transparent"

                    Material.theme: above.Material.theme
                    Material.accent: above.Material.accent
                    Material.background: above.Material.background
                    Material.foreground: above.Material.foreground
                }
            }
        }
    }

    // The hosts and their displays. Right-to-left languages mirror it; the
    // Translator sets the application's layout direction.
    Item {
        anchors.fill: parent
        visible: !win.watching
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true

        ColumnLayout {
            anchors.fill: parent
            anchors.margins: 28
            spacing: 16

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label {
                    text: "Tailview"
                    font.pixelSize: 26
                    font.weight: Font.DemiBold
                }
                Item { Layout.fillWidth: true }
                Spinner {
                    objectName: "searching"
                    active: backend.searching && !win.watching
                    size: 28
                    padding: 0
                }
                Label {
                    Layout.fillWidth: true
                    Layout.maximumWidth: implicitWidth
                    elide: Text.ElideRight
                    text: qsTr("A adds · R looks again · ? keys")
                    color: theme.colors.muted
                }
            }

            Rectangle {
                objectName: "message"
                Layout.fillWidth: true
                visible: backend.message !== ""
                implicitHeight: messageLabel.implicitHeight + 24
                radius: theme.radius
                color: "transparent"
                border.color: theme.colors.red

                Label {
                    id: messageLabel
                    anchors.fill: parent
                    anchors.margins: 12
                    text: backend.message
                    color: theme.colors.red
                    wrapMode: Text.Wrap
                    horizontalAlignment: Text.AlignLeft
                    verticalAlignment: Text.AlignVCenter
                }
                TapHandler { onTapped: backend.dismissMessage() }
            }

            Item {
                Layout.fillWidth: true
                Layout.fillHeight: true

                ListView {
                    id: list
                    objectName: "hosts"
                    anchors.fill: parent
                    clip: true
                    focus: true
                    model: backend.hosts
                    boundsBehavior: Flickable.StopAtBounds
                    highlightMoveDuration: 0
                    keyNavigationEnabled: true
                    section.property: "hostName"
                    section.delegate: Label {
                        required property string section
                        width: ListView.view.width
                        topPadding: 16
                        bottomPadding: 6
                        leftPadding: 16
                        rightPadding: 16
                        text: section
                        horizontalAlignment: Text.AlignLeft
                        color: theme.accent
                        font.weight: Font.DemiBold
                        elide: Text.ElideRight
                    }

                    // The list starts over whenever a host answers, so the
                    // selection is found again by what it was.
                    property string keptHost
                    property string keptDisplay
                    Connections {
                        target: backend.hosts
                        function onModelAboutToBeReset() {
                            list.keptHost = list.currentItem ? list.currentItem.hostUrl : ""
                            list.keptDisplay = list.currentItem ? list.currentItem.displayId : ""
                        }
                        function onModelReset() {
                            const found = backend.hosts.find(list.keptHost, list.keptDisplay)
                            list.currentIndex = found >= 0 ? found : (list.count > 0 ? 0 : -1)
                        }
                    }

                    delegate: Item {
                        id: row
                        required property int index
                        required property string hostUrl
                        required property string displayId
                        required property string displayName
                        required property int pixelWidth
                        required property int pixelHeight
                        required property int refreshRate
                        required property bool primary
                        required property bool reachable
                        required property bool pending
                        required property string error
                        required property bool manual
                        required property bool madeScreen
                        required property bool android

                        width: ListView.view.width
                        height: 60

                        Rectangle {
                            anchors.fill: parent
                            radius: theme.radius
                            color: row.ListView.isCurrentItem ? theme.colors.selection : "transparent"
                            border.color: hover.hovered && !row.ListView.isCurrentItem ? theme.colors.selection : "transparent"
                        }

                        ColumnLayout {
                            anchors.left: parent.left
                            anchors.right: tag.left
                            anchors.leftMargin: 16
                            anchors.rightMargin: 12
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 2

                            Label {
                                Layout.fillWidth: true
                                text: row.reachable ? row.displayName
                                                    : row.pending ? qsTr("Asking the host…") : qsTr("Not reachable")
                                font.pixelSize: 16
                                elide: Text.ElideRight
                                horizontalAlignment: Text.AlignLeft
                            }
                            Label {
                                Layout.fillWidth: true
                                text: row.madeScreen ? qsTr("Sized to this window, and resized with it")
                                      : row.reachable && row.android ? qsTr("Over wireless debugging")
                                      : row.reachable
                                      ? (row.displayName !== row.displayId ? row.displayId + " · " : "")
                                        + qsTr("%1 × %2 at %3 Hz").arg(row.pixelWidth).arg(row.pixelHeight).arg(row.refreshRate)
                                      : row.error
                                color: theme.colors.muted
                                elide: Text.ElideRight
                                horizontalAlignment: Text.AlignLeft
                            }
                        }

                        Label {
                            id: tag
                            anchors.right: parent.right
                            anchors.rightMargin: 16
                            anchors.verticalCenter: parent.verticalCenter
                            text: row.primary ? qsTr("Main display") : row.manual && !row.reachable ? qsTr("Delete removes it") : ""
                            color: theme.colors.muted
                        }

                        HoverHandler { id: hover }
                        TapHandler {
                            onTapped: {
                                list.currentIndex = row.index
                                list.forceActiveFocus()
                                win.connectCurrent()
                            }
                        }
                    }
                }

                Label {
                    objectName: "empty"
                    anchors.centerIn: parent
                    width: Math.min(parent.width, 420)
                    visible: list.count === 0
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.Wrap
                    color: theme.colors.muted
                    text: backend.searching ? qsTr("Looking for computers on your tailnet…")
                                            : qsTr("No computer on your tailnet is sharing its screen. Press A to add one by its name.")
                }
            }
        }
    }

    // The remote screen.
    Item {
        anchors.fill: parent
        visible: win.watching

        RemotePicture {
            id: picture
            objectName: "picture"
            readonly property real ratio: win.devicePixelRatio
            // A screen made for this window comes pixel for pixel. A
            // compositor makes screens in steps, so it may fall a few
            // pixels short of the window; it is larger only for the
            // moment it takes to follow a window made smaller.
            readonly property bool exact: backend.madeScreen
                                          && sourceSize.width <= Math.ceil(parent.width * ratio)
                                          && sourceSize.height <= Math.ceil(parent.height * ratio)
            // Any other is as large as fits.
            readonly property real grown: exact || sourceSize.width <= 0 || sourceSize.height <= 0 ? 1
                : Math.min(parent.width * ratio / sourceSize.width, parent.height * ratio / sourceSize.height)
            width: Math.round(sourceSize.width * grown) / ratio
            height: Math.round(sourceSize.height * grown) / ratio
            x: Math.round((parent.width - width) / 2 * ratio) / ratio
            y: Math.round((parent.height - height) / 2 * ratio) / ratio
            onSourceSizeChanged: win.fitToPicture()
            Component.onCompleted: backend.showOn(picture)
        }

        RemoteInput {
            id: remoteInput
            objectName: "remoteInput"
            anchors.fill: parent
            target: backend
            active: win.streaming
            contentRect: Qt.rect(picture.x, picture.y, picture.width, picture.height)
            cursorName: backend.cursorName
            cursorHidden: backend.cursorEmbedded
            stalled: backend.link === "stalled"
            onDisconnectRequested: backend.stop()
            onFullScreenRequested: win.visibility === Window.FullScreen ? win.showNormal() : win.showFullScreen()
            onStatsRequested: win.showStats = !win.showStats
            onSoundRequested: {
                backend.moveSound()
                win.toast(backend.sound === "here" ? qsTr("The sound of %1 plays here").arg(backend.hostName)
                        : backend.sound === "there" ? qsTr("The sound plays on %1").arg(backend.hostName)
                                                    : qsTr("%1 sends no sound").arg(backend.hostName))
            }
            onCaptureToggled: win.toast(capturing ? qsTr("Shortcuts go to %1").arg(backend.hostName)
                                                  : qsTr("This computer has its shortcuts back") + "\n"
                                                    + qsTr("%1 sends them to %2 again").arg(shortcuts.shortcutsHere).arg(backend.hostName))
            onDroppedWhileStalled: count => win.toast(qsTr("%n keys and clicks made while the connection stalled were left out", "", count))
        }

        Above {
            anchors.centerIn: parent
            lifted: picture.lifted
            shown: win.watching && !win.streaming
            width: connectingColumn.implicitWidth + 48
            height: connectingColumn.implicitHeight + 40

            Rectangle {
                objectName: "connecting"
                anchors.fill: parent
                radius: theme.radius
                color: theme.background
            }
            ColumnLayout {
                id: connectingColumn
                anchors.centerIn: parent
                spacing: 12

                Spinner {
                    Layout.alignment: Qt.AlignHCenter
                    active: win.watching && !win.streaming
                }
                Label {
                    Layout.alignment: Qt.AlignHCenter
                    text: backend.state === "reconnecting" ? qsTr("Reconnecting to %1…").arg(backend.hostName)
                                                           : qsTr("Connecting to %1…").arg(backend.hostName)
                    font.pixelSize: 16
                }
                Label {
                    Layout.alignment: Qt.AlignHCenter
                    text: qsTr("Esc stops")
                    color: theme.colors.muted
                }
            }
        }

        Above {
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.margins: 12
            lifted: picture.lifted
            shown: win.showStats && win.streaming
            width: statsLabel.implicitWidth + 24
            height: statsLabel.implicitHeight + 20

            Rectangle {
                objectName: "stats"
                anchors.fill: parent
                radius: theme.radius
                color: Qt.rgba(0, 0, 0, 0.7)
            }

            Label {
                id: statsLabel
                readonly property var s: backend.stats
                anchors.centerIn: parent
                color: "white"
                font.family: "monospace"
                lineHeight: 1.2
                text: [
                    qsTr("%1 at %2 × %3").arg(s.codec || "").arg(s.width || 0).arg(s.height || 0),
                    qsTr("%1 fps · %2 Mbit/s").arg(s.fps || 0).arg(s.mbps || 0),
                    qsTr("Round trip %1 ms").arg(s.rttMs >= 0 ? s.rttMs : "–"),
                    qsTr("Keys take %1 ms there and back, %2 ms at best").arg(s.pingMs >= 0 ? s.pingMs : "–")
                                                                         .arg(s.bestPingMs >= 0 ? s.bestPingMs : "–"),
                    s.hardware ? qsTr("Decoded on the GPU in %1 ms").arg(s.decodeMs || 0)
                               : qsTr("Decoded on the CPU in %1 ms").arg(s.decodeMs || 0),
                    qsTr("Packets lost: %1 · recovered: %2").arg(s.lost || 0).arg(s.recovered || 0)
                ].concat(s.sound ? [qsTr("Sound waits %1 ms · gaps: %2").arg(s.soundWaitMs).arg(s.soundGaps)] : []).join("\n")
            }
        }

        Above {
            id: linkChip
            anchors.top: parent.top
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.topMargin: 16
            lifted: picture.lifted
            shown: win.streaming && backend.link !== ""
            width: Math.min(parent.width - 48, linkColumn.implicitWidth + 32)
            height: linkColumn.implicitHeight + 20

            Rectangle {
                objectName: "link"
                anchors.fill: parent
                radius: theme.radius
                color: theme.background
                border.color: backend.link === "stalled" || backend.link === "pictureLost" ? theme.colors.red
                                                                                          : theme.colors.yellow
            }

            ColumnLayout {
                id: linkColumn
                anchors.fill: parent
                anchors.topMargin: 10
                anchors.bottomMargin: 10
                anchors.leftMargin: 16
                anchors.rightMargin: 16
                spacing: 2

                Label {
                    objectName: "linkText"
                    Layout.fillWidth: true
                    text: win.linkText()
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.Wrap
                }
                Label {
                    Layout.fillWidth: true
                    // What to do about it, where there is something.
                    readonly property string hint: backend.link === "stalled"
                                                   ? qsTr("Keys and clicks are left out until it answers")
                                                   : backend.link !== "asleep" ? ""
                                                   : backend.android ? qsTr("Click to wake it")
                                                                     : qsTr("Move the pointer to wake it")
                    visible: hint !== ""
                    text: hint
                    color: theme.colors.muted
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.Wrap
                }
            }
        }

        Above {
            anchors.top: linkChip.visible ? linkChip.bottom : parent.top
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.topMargin: linkChip.visible ? 8 : 16
            lifted: picture.lifted
            shown: toastBox.opacity > 0
            width: Math.min(parent.width - 48, toastLabel.implicitWidth + 32)
            height: toastLabel.implicitHeight + 20

            Rectangle {
                id: toastBox
                objectName: "toast"
                anchors.fill: parent
                radius: theme.radius
                color: theme.background
                opacity: 0
                Behavior on opacity { NumberAnimation { duration: 200 } }

                Label {
                    id: toastLabel
                    anchors.fill: parent
                    anchors.margins: 10
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    wrapMode: Text.Wrap
                }
            }
            Timer {
                id: toastTimer
                interval: 5000
                onTriggered: toastBox.opacity = 0
            }
        }
    }

    Popup {
        id: adding
        objectName: "addHost"
        anchors.centerIn: Overlay.overlay
        width: Math.min(win.width - 48, 480)
        modal: true
        focus: true
        padding: 24
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }

        property bool invalid: false
        function add() {
            if (backend.addHost(address.text))
                close()
            else
                invalid = true
        }
        onOpened: {
            address.text = ""
            invalid = false
            address.forceActiveFocus()
        }
        onClosed: list.forceActiveFocus()

        ColumnLayout {
            anchors.fill: parent
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                Layout.fillWidth: true
                text: qsTr("Add a host")
                horizontalAlignment: Text.AlignLeft
                font.pixelSize: 18
                font.weight: Font.DemiBold
            }
            Label {
                Layout.fillWidth: true
                text: qsTr("Its name or address on your tailnet.")
                color: theme.colors.muted
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignLeft
            }
            TextField {
                id: address
                objectName: "address"
                Layout.fillWidth: true
                placeholderText: qsTr("Name or address")
                Material.roundedScale: theme.radius
                onAccepted: adding.add()
                onTextEdited: adding.invalid = false
            }
            Label {
                Layout.fillWidth: true
                visible: adding.invalid
                text: qsTr("That isn't an address.")
                horizontalAlignment: Text.AlignLeft
                color: theme.colors.red
            }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                spacing: 8

                Button {
                    text: qsTr("Cancel")
                    flat: true
                    Material.roundedScale: theme.radius
                    onClicked: adding.close()
                }
                MainButton {
                    objectName: "addButton"
                    text: qsTr("Add")
                    onClicked: adding.add()
                }
            }
        }
    }

    // What the owner of an Android device has to do there before this computer
    // may show it: the first time, and when its wireless debugging went off.
    Popup {
        id: phone
        objectName: "phoneSetup"
        anchors.centerIn: Overlay.overlay
        width: Math.min(win.width - 48, 480)
        modal: true
        focus: true
        padding: 24
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }

        // closed, unpaired, asking or wrongCode.
        property string trouble
        readonly property bool wantsCode: trouble !== "asking"
        // One paired before only has to be let in again.
        readonly property bool ready: !wantsCode || code.text.length === 6 || (trouble === "closed" && code.text === "")
        function go() {
            if (!ready)
                return
            close()
            backend.setUpPhone(wantsCode ? code.text : "", wantsCode && keepOpen.checked, win.viewer())
        }
        onOpened: {
            code.text = ""
            if (wantsCode)
                code.forceActiveFocus()
            else
                phoneButton.forceActiveFocus()
        }
        onClosed: list.forceActiveFocus()

        Connections {
            target: backend
            function onPhoneSetupNeeded(trouble) {
                phone.trouble = trouble
                phone.open()
            }
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                Layout.fillWidth: true
                text: qsTr("Let this computer in on %1").arg(backend.hostName)
                horizontalAlignment: Text.AlignLeft
                font.pixelSize: 18
                font.weight: Font.DemiBold
                wrapMode: Text.Wrap
            }
            Label {
                Layout.fillWidth: true
                visible: phone.trouble === "wrongCode"
                text: qsTr("Nothing there took that code. It changes every time, and has to stay on the device's screen until this connects.")
                color: theme.colors.red
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignLeft
            }
            Label {
                Layout.fillWidth: true
                visible: !phone.wantsCode
                text: qsTr("It is asking whether to allow this computer. Allow it there, then connect.")
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignLeft
            }
            Label {
                Layout.fillWidth: true
                visible: phone.trouble === "closed"
                text: qsTr("On the device, turn on Wireless debugging in Settings, under Developer options.")
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignLeft
            }
            Label {
                Layout.fillWidth: true
                visible: phone.trouble === "closed"
                text: qsTr("If there are no Developer options, tap Build number seven times under About phone.")
                color: theme.colors.muted
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignLeft
            }
            Label {
                Layout.fillWidth: true
                visible: phone.wantsCode
                text: phone.trouble === "closed"
                      ? qsTr("The first time, also tap Wireless debugging, then Pair device with pairing code, and type the code here.")
                      : qsTr("On the device, open Wireless debugging in Settings, under Developer options, tap Pair device with pairing code, and type the code here.")
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignLeft
            }
            TextField {
                id: code
                objectName: "code"
                Layout.fillWidth: true
                visible: phone.wantsCode
                placeholderText: qsTr("Pairing code")
                inputMethodHints: Qt.ImhDigitsOnly
                maximumLength: 6
                validator: RegularExpressionValidator { regularExpression: /[0-9]*/ }
                Material.roundedScale: theme.radius
                onAccepted: phone.go()
            }
            CheckBox {
                id: keepOpen
                objectName: "keepOpen"
                Layout.fillWidth: true
                Layout.leftMargin: -leftPadding
                visible: phone.wantsCode
                text: qsTr("Keep it reachable without Wi-Fi")
            }
            Label {
                Layout.fillWidth: true
                visible: phone.wantsCode
                text: qsTr("Until it restarts, it then listens on every network it joins, for computers it knows. This turns on its USB debugging too.")
                color: theme.colors.muted
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignLeft
            }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                spacing: 8

                Button {
                    text: qsTr("Cancel")
                    flat: true
                    Material.roundedScale: theme.radius
                    onClicked: phone.close()
                }
                MainButton {
                    id: phoneButton
                    objectName: "phoneButton"
                    text: qsTr("Connect")
                    enabled: phone.ready
                    onClicked: phone.go()
                    Keys.onReturnPressed: phone.go()
                }
            }
        }
    }

    Popup {
        id: help
        objectName: "help"
        onAboutToShow: remoteInput.loadShortcuts()
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 24
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }

        ColumnLayout {
            id: helpRows

            // As wide as the longest shortcut, whatever they are set to.
            property real keysWidth: 96

            spacing: 8
            // A popup is not an Item and doesn't inherit the window's
            // mirroring, so its content opts in.
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Repeater {
                model: [
                    { keys: "↑ ↓", action: qsTr("Pick a display") },
                    { keys: "Enter", action: qsTr("Watch it") },
                    { keys: "A", action: qsTr("Add a host by its address") },
                    { keys: "Delete", action: qsTr("Remove a host added by hand") },
                    { keys: "R", action: qsTr("Look for hosts again") },
                    { keys: "?", action: qsTr("Show or hide the shortcuts") },
                    { keys: "Q", action: qsTr("Quit") },
                    { keys: "", heading: true, action: qsTr("While watching:") },
                    { keys: remoteInput.shortcuts.shortcutsHere, action: qsTr("Give this computer its shortcuts back, or send them again") },
                    { keys: remoteInput.shortcuts.fullScreen, action: qsTr("Full screen") },
                    { keys: remoteInput.shortcuts.disconnect, action: qsTr("Disconnect") },
                    { keys: remoteInput.shortcuts.numbers, action: qsTr("Show or hide the numbers") },
                    { keys: remoteInput.shortcuts.sound, action: qsTr("Play the sound here, or on the computer itself") }
                ].filter(row => row.heading || row.keys !== "")
                delegate: RowLayout {
                    required property var modelData
                    spacing: 24

                    Label {
                        onImplicitWidthChanged: helpRows.keysWidth = Math.max(helpRows.keysWidth, implicitWidth)
                        Layout.preferredWidth: helpRows.keysWidth
                        visible: modelData.keys !== ""
                        text: modelData.keys
                        horizontalAlignment: Text.AlignLeft
                        color: theme.accent
                        font.bold: true
                    }
                    Label {
                        Layout.topMargin: modelData.keys === "" ? 12 : 0
                        text: modelData.action
                        horizontalAlignment: Text.AlignLeft
                        color: modelData.keys === "" ? theme.colors.muted : theme.foreground
                    }
                }
            }
        }
    }
}
