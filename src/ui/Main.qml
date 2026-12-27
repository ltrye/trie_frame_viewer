import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts
import QtQuick.Dialogs
import QtQml.Models
import Trie.FrameViewer
import Trie.Window

Controls.ApplicationWindow {
    id: app
    required property var player
    required property var preferences
    required property var windowsIntegration
    required property var resourceMonitor
    property bool backgroundAvailable: false
    property url externalUrl
    width: Theme.defaultWidth
    height: Theme.defaultHeight
    minimumWidth: Theme.minimumWidth
    minimumHeight: Theme.minimumHeight
    visible: true
    title: (player.loaded ? player.fileName + (player.dirty ? " •" : "") + " — " : "") + "Trie FrameViewer"
    color: Theme.background
    font.family: Theme.font
    font.pixelSize: Theme.textBody
    palette.window: Theme.background
    palette.windowText: Theme.ink
    palette.base: Theme.surface
    palette.text: Theme.ink
    palette.button: Theme.elevated
    palette.buttonText: Theme.ink
    palette.highlight: Theme.accentSurface
    palette.highlightedText: Theme.ink
    palette.light: Theme.border
    palette.mid: Theme.border
    palette.dark: Theme.background
    readonly property bool alwaysOnTop: windowChrome.alwaysOnTop
    property string pendingAction: ""
    property url pendingUrl
    property bool allowClose: false
    property bool savingForContinuation: false
    property bool cinemaMode: false
    property int cinemaRestoreVisibility: Window.Windowed
    property bool changingCinemaVisibility: false
    readonly property bool textInputActive: activeFocusItem !== null && typeof activeFocusItem.selectAll === "function"
    Binding {
        target: Theme
        property: "dark"
        value: preferences.theme === "dark"
    }

    WindowChrome {
        id: windowChrome
        objectName: "windowChrome"
        window: app
        dark: Theme.dark
        captionColor: Theme.titleBar
        textColor: Theme.ink
        borderColor: Theme.titleBar
    }
    function actionLabel(id) {
        for (const action of preferences.actions)
            if (action.id === id)
                return action.label;
        return id;
    }
    function tooltip(id) {
        return actionLabel(id) + " · " + preferences.shortcut(id);
    }
    function bookmark() {
        player.addBookmark(Theme.bookmarkColors[player.bookmarks.count % Theme.bookmarkColors.length]);
    }
    function setCinemaMode(enabled) {
        if (cinemaMode === enabled || (enabled && !player.loaded))
            return;
        changingCinemaVisibility = true;
        if (enabled) {
            cinemaRestoreVisibility = visibility;
            cinemaMode = true;
            reviewStage.forceActiveFocus();
            visibility = Window.FullScreen;
        } else {
            cinemaMode = false;
            // Leave fullscreen fully before applying a maximized restore.
            visibility = cinemaRestoreVisibility === Window.Maximized ? Window.Windowed : cinemaRestoreVisibility;
        }
        finishCinemaTransition.restart();
    }
    Timer {
        id: finishCinemaTransition
        interval: 0
        onTriggered: {
            // Windows can report a restored normal state while leaving fullscreen.
            // Reapply maximized after that native transition has completed.
            if (!app.cinemaMode && app.cinemaRestoreVisibility === Window.Maximized)
                app.showMaximized();
            app.changingCinemaVisibility = false;
        }
    }
    onVisibilityChanged: {
        if (!changingCinemaVisibility && cinemaMode && visibility !== Window.FullScreen && visibility !== Window.Minimized)
            cinemaMode = false;
    }
    function guarded(action) {
        if (player.dirty) {
            pendingAction = action;
            unsaved.open();
        } else
            continueAction(action);
    }
    function continueAction(action) {
        pendingAction = "";
        if (action === "openMedia")
            mediaDialog.open();
        else if (action === "openProject")
            projectDialog.open();
        else if (action === "close" || action === "background") {
            allowClose = true;
            if (action === "close")
                Qt.quit();
            else
                hideForBackground();
        } else if (action === "drop")
            openUrl(pendingUrl);
    }
    function exitApplication() {
        guarded("close");
    }
    function hideForBackground() {
        cinemaMode = false;
        finishCinemaTransition.stop();
        changingCinemaVisibility = false;
        player.unloadMedia();
        hide();
        allowClose = false;
    }
    function openExternalUrl(url) {
        externalUrl = url;
        externalOpen.restart();
    }
    Timer {
        id: externalOpen
        interval: 0
        onTriggered: {
            if (!String(app.externalUrl).length)
                return;
            if (unsaved.visible || app.savingForContinuation || saveDialog.visible || settingsDialog.visible || mediaDialog.visible || projectDialog.visible || relinkDialog.visible || relinkPrompt.visible || exportDialog.visible || exportVideoOptions.visible || exportProgress.visible || aboutDialog.visible || reviewStage.editingBookmark) {
                interval = 100;
                restart();
                return;
            }
            interval = 0;
            app.pendingUrl = app.externalUrl;
            app.externalUrl = "";
            app.guarded("drop");
        }
    }
    function openUrl(url) {
        if (String(url).toLowerCase().endsWith(".tfv") || String(url).toLowerCase().endsWith(".tfv.autosave"))
            player.openProject(url);
        else
            player.openMedia(url);
    }
    function dispatch(action) {
        if (action === "openMedia" || action === "openProject" || action === "close")
            guarded(action);
        else if (action === "saveProject" || action === "saveProjectAs") {
            if (!player.loaded)
                return;
            if (action === "saveProject" && player.projectPath.length)
                player.saveProject("");
            else
                saveDialog.openForMedia();
        } else if (action === "bookmark")
            bookmark();
        else if (action === "settings")
            settingsDialog.openTab(0);
        else if (action === "shortcuts")
            settingsDialog.openTab(1);
        else if (action === "about")
            aboutDialog.open();
        else if (action === "mute")
            preferences.toggleMute();
        else if (action === "resetRange")
            player.resetRange();
        else if (action === "flipVertical")
            player.flip(true);
        else if (action === "rotateCounterclockwise")
            player.rotate(-90);
        else if (action === "zoomIn")
            player.zoom *= preferences.zoomWheelFactor;
        else if (action === "zoomOut")
            player.zoom /= preferences.zoomWheelFactor;
        else if (action === "exportRange") {
            if (player.loaded && !player.clipExporter.busy)
                exportDialog.openForRange();
        } else if (action === "exportVideo") {
            if (player.loaded && !player.clipExporter.busy)
                exportVideoOptions.openForVideo();
        } else if (action === "alwaysOnTop") {
            windowChrome.alwaysOnTop = !windowChrome.alwaysOnTop;
        } else if (action === "cinemaMode")
            setCinemaMode(!cinemaMode);
        else if (action === "exitCinemaMode")
            setCinemaMode(false);
        else if (action === "fullscreen") {
            if (cinemaMode)
                setCinemaMode(false);
            else
                visibility = visibility === Window.FullScreen ? Window.Windowed : Window.FullScreen;
        } else
            player.execute(action);
    }
    onClosing: close => {
        if (allowClose)
            return;
        if (backgroundAvailable && preferences.keepRunningInBackground) {
            close.accepted = false;
            guarded("background");
        } else if (player.dirty) {
            close.accepted = false;
            pendingAction = "close";
            unsaved.open();
        }
    }
    Instantiator {
        model: preferences.actions
        delegate: Shortcut {
            required property var modelData
            sequence: modelData.shortcut
            autoRepeat: modelData.id !== "cinemaMode" && modelData.id !== "exitCinemaMode"
            enabled: modelData.shortcut.length > 0 && (modelData.id === "cinemaMode" || !app.textInputActive) && !reviewStage.editingBookmark && !settingsDialog.visible && !exportVideoOptions.visible && !exportProgress.visible && !exportDialog.visible && !unsaved.visible && !aboutDialog.visible && (modelData.id !== "exitCinemaMode" || (app.cinemaMode && !reviewStage.popupOpen))
            onActivated: app.dispatch(modelData.id)
        }
    }
    FileDialog {
        id: mediaDialog
        title: qsTr("Open Media")
        nameFilters: [qsTr("Footage (*.mp4 *.mov *.mkv *.avi *.webm *.m4v *.png *.jpg *.jpeg *.bmp *.tif *.tiff)"), qsTr("All files (*)")]
        onAccepted: player.openMedia(selectedFile)
    }
    FileDialog {
        id: projectDialog
        title: qsTr("Open a FrameViewer project")
        nameFilters: [qsTr("FrameViewer projects (*.tfv *.tfv.autosave)")]
        onAccepted: player.openProject(selectedFile)
    }
    FileDialog {
        id: saveDialog
        objectName: "saveProjectDialog"
        function prepareForMedia() {
            const suggestion = String(player.suggestedProjectUrl);
            currentFolder = suggestion.slice(0, suggestion.lastIndexOf("/") + 1);
            selectedFile = player.suggestedProjectUrl;
        }
        function openForMedia() {
            prepareForMedia();
            open();
        }
        title: qsTr("Save project")
        fileMode: FileDialog.SaveFile
        defaultSuffix: "tfv"
        nameFilters: [qsTr("FrameViewer projects (*.tfv)")]
        onAccepted: {
            const success = player.saveProject(selectedFile);
            if (success && app.savingForContinuation)
                app.continueAction(app.pendingAction);
            app.savingForContinuation = false;
        }
        onRejected: app.savingForContinuation = false
    }
    FileDialog {
        id: relinkDialog
        title: qsTr("Locate the original footage")
        onAccepted: player.relinkMedia(selectedFile)
    }
    FileDialog {
        id: exportDialog
        objectName: "exportClipDialog"
        property bool wholeVideo: false
        property string resolutionId: ""
        function prepareForRange() {
            wholeVideo = false;
            resolutionId = "";
            const suggestion = String(player.suggestedClipUrl);
            currentFolder = suggestion.slice(0, suggestion.lastIndexOf("/") + 1);
            selectedFile = player.suggestedClipUrl;
        }
        function openForRange() {
            prepareForRange();
            open();
        }
        function prepareForVideo(id) {
            wholeVideo = true;
            resolutionId = id;
            const suggestion = String(player.suggestedVideoExportUrl(id));
            currentFolder = suggestion.slice(0, suggestion.lastIndexOf("/") + 1);
            selectedFile = player.suggestedVideoExportUrl(id);
        }
        function openForVideo(id) {
            prepareForVideo(id);
            open();
        }
        title: wholeVideo ? qsTr("Export current video to MP4") : qsTr("Export Time range to new clip")
        fileMode: FileDialog.SaveFile
        defaultSuffix: "mp4"
        nameFilters: [qsTr("MP4 clips (*.mp4)")]
        onAccepted: {
            if (wholeVideo)
                player.exportVideo(selectedFile, resolutionId);
            else
                player.exportRange(selectedFile);
            exportProgress.begin();
        }
    }
    ExportProgressDialog {
        id: exportProgress
        parent: Controls.Overlay.overlay
        exporter: app.player.clipExporter
    }
    ExportVideoDialog {
        id: exportVideoOptions
        parent: Controls.Overlay.overlay
        preferences: app.preferences
        player: app.player
        onResolutionChosen: id => exportDialog.openForVideo(id)
    }
    Connections {
        target: player
        function onMediaChanged() {
            if (!player.loaded && app.cinemaMode)
                app.setCinemaMode(false);
        }
        function onRelinkRequired(missingPath) {
            relinkPrompt.text = qsTr("Locate the original footage to restore this project:\n") + missingPath;
            relinkPrompt.open();
        }
    }
    Controls.Dialog {
        id: relinkPrompt
        property string text: ""
        title: qsTr("Relink footage")
        modal: true
        anchors.centerIn: parent
        width: Math.min(480, app.width - Theme.spaceXl * 2)
        standardButtons: Controls.Dialog.Open | Controls.Dialog.Cancel
        contentItem: Text {
            text: relinkPrompt.text
            color: Theme.ink
            wrapMode: Text.Wrap
            font.family: Theme.font
            font.pixelSize: Theme.textBody
        }
        onAccepted: relinkDialog.open()
    }
    Controls.Dialog {
        id: unsaved
        objectName: "unsavedProjectDialog"
        title: qsTr("Save your project?")
        modal: true
        anchors.centerIn: parent
        width: 430
        standardButtons: Controls.Dialog.Save | Controls.Dialog.Discard | Controls.Dialog.Cancel
        contentItem: Text {
            text: qsTr("Your project has unsaved bookmarks or review settings.")
            color: Theme.ink
            font.family: Theme.font
            font.pixelSize: Theme.textBody
            wrapMode: Text.WordWrap
        }
        onAccepted: {
            if (player.projectPath.length) {
                if (player.saveProject(""))
                    app.continueAction(app.pendingAction);
            } else {
                app.savingForContinuation = true;
                saveDialog.openForMedia();
            }
        }
        onDiscarded: app.continueAction(app.pendingAction)
        onRejected: app.pendingAction = ""
    }
    Controls.Dialog {
        id: aboutDialog
        title: qsTr("Trie FrameViewer")
        modal: true
        anchors.centerIn: parent
        width: Math.min(400, app.width - Theme.spaceXl * 2)
        standardButtons: Controls.Dialog.Close
        contentItem: Text {
            text: qsTr("Version %1\n\nAnimation reference and playblast review.\nSave bookmarks and review settings in a .tfv project.").arg(Qt.application.version)
            color: Theme.ink
            font.family: Theme.font
            font.pixelSize: Theme.textBody
            wrapMode: Text.WordWrap
        }
    }
    SettingsDialog {
        id: settingsDialog
        parent: Controls.Overlay.overlay
        preferences: app.preferences
        player: app.player
        backgroundAvailable: app.backgroundAvailable
        windowsIntegration: app.windowsIntegration
    }
    DropArea {
        anchors.fill: parent
        onDropped: drop => {
            if (drop.hasUrls && drop.urls.length) {
                app.pendingUrl = drop.urls[0];
                app.guarded("drop");
                drop.acceptProposedAction();
            }
        }
        Rectangle {
            anchors.fill: parent
            color: Theme.accentSurface
            opacity: 0.15
            visible: parent.containsDrag
            z: 10
        }
    }
    ColumnLayout {
        anchors.fill: parent
        spacing: 0
        AppMenuBar {
            Layout.fillWidth: true
            Layout.preferredHeight: Theme.menuBarHeight
            player: app.player
            preferences: app.preferences
            fullScreen: app.visibility === Window.FullScreen
            alwaysOnTop: app.alwaysOnTop
            cinemaMode: app.cinemaMode
            visible: !app.cinemaMode
            onActionRequested: action => app.dispatch(action)
        }
        Rectangle {
            Layout.fillWidth: true
            height: 1
            color: Theme.border
            visible: !app.cinemaMode
        }
        ReviewStage {
            id: reviewStage
            Layout.fillWidth: true
            Layout.fillHeight: true
            player: app.player
            preferences: app.preferences
            resourceMonitor: app.resourceMonitor
            cinemaMode: app.cinemaMode
            onOpenRequested: app.dispatch("openMedia")
        }
    }
    Rectangle {
        anchors {
            left: parent.left
            right: parent.right
            top: parent.top
            margins: Theme.spaceLg
            topMargin: Theme.menuBarHeight + Theme.spaceMd
        }
        height: errorText.implicitHeight + Theme.spaceLg * 2
        radius: Theme.radiusMd
        color: Theme.warningSurface
        visible: player.error.length > 0 && !app.cinemaMode
        z: 20
        Text {
            id: errorText
            anchors {
                left: parent.left
                right: dismiss.left
                verticalCenter: parent.verticalCenter
                margins: Theme.spaceLg
            }
            text: player.error
            color: Theme.warning
            font.family: Theme.font
            font.pixelSize: Theme.textBody
            wrapMode: Text.WordWrap
        }
        ToolButton {
            id: dismiss
            anchors {
                right: parent.right
                verticalCenter: parent.verticalCenter
                rightMargin: Theme.spaceSm
            }
            iconName: "close"
            hint: qsTr("Dismiss")
            onClicked: player.clearError()
        }
    }
}
