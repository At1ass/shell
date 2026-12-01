pragma Singleton
pragma ComponentBehavior: Bound

import QtQuick
import Quickshell
import Quickshell.Io
import qs.src.core.config

Singleton {
    id: root

    function init() {}

    property bool gamingModeActive: false
    readonly property bool busy: _phase !== ""
    property string errorMessage: ""
    property string _phase: ""
    property int _revision: 0
    property int _index: 0
    property var _targets: ({})
    property var _saved: ({})
    property var _keys: []
    property string _failure: ""
    property bool _restored: false
    property bool _timedOut: false
    readonly property string _session: Quickshell.env("HYPRLAND_INSTANCE_SIGNATURE")

    function _configuredValues() {
        const values = {}
        if (AppConfig.gmHyprDisableAnimations) values["animations:enabled"] = "false"
        if (AppConfig.gmHyprDisableBlur) values["decoration:blur:enabled"] = "false"
        if (AppConfig.gmHyprDisableShadows) values["decoration:shadow:enabled"] = "false"
        if (AppConfig.gmHyprGaps === 0) {
            values["general:gaps_in"] = "0"
            values["general:gaps_out"] = "0"
        }
        if (AppConfig.gmHyprRounding === 0) values["decoration:rounding"] = "0"
        return values
    }

    function _safeValues(values) {
        const safe = {}
        for (const key of ["animations:enabled", "decoration:blur:enabled", "decoration:shadow:enabled",
                "general:gaps_in", "general:gaps_out", "decoration:rounding"]) {
            const value = values?.[key]
            if (value === undefined || value === null) continue
            const text = String(value)
            if (key.endsWith(":enabled")) {
                if (/^(true|false|1|0)$/.test(text)) safe[key] = text
            } else if (/^-?\d+(?:\.\d+)?(?:[ ,]+-?\d+(?:\.\d+)?){0,3}$/.test(text)) {
                safe[key] = text
            }
        }
        return safe
    }

    function _restoreOnStartup() {
        if (_restored || !AppConfig.stateReady || !AppConfig.ready) return
        _restored = true
        const stored = AppConfig.stateData?.gamingMode
        if (!stored?.active) return
        if (stored.session && stored.session !== _session) {
            if (stored.restoring) _save("clear", {active: false, savedState: {}, restoring: false})
            else enableGamingMode()
            return
        }
        _saved = _safeValues(stored.savedState)
        const requested = _safeValues(stored.appliedState ?? _configuredValues())
        _targets = {}
        for (const key of Object.keys(_saved)) {
            if (requested[key] !== undefined) _targets[key] = requested[key]
        }
        if (stored.restoring) _runBatch("restore", _saved)
        else _runBatch("apply", _targets)
    }

    Connections {
        target: AppConfig
        function onStateReadyChanged() { root._restoreOnStartup() }
        function onReadyChanged() { root._restoreOnStartup() }
        function onStateSaveFinished(revision, success) {
            if (root._revision !== 0 && revision >= root._revision)
                root._stateWritten(success)
            else if (root._revision !== 0) AppConfig.flushState()
        }
    }

    Component.onCompleted: _restoreOnStartup()

    function _save(phase, values) {
        if (!AppConfig.stateWritable) {
            _fail("Gaming mode could not save its state. Check state.json.")
            return
        }
        _phase = phase
        _revision = AppConfig.updateState("gamingMode", values)
        AppConfig.flushState()
    }

    function _stateWritten(success) {
        _revision = 0
        if (!success) {
            _fail("Gaming mode could not save its state. Check state.json.")
            return
        }
        if (_phase === "save") _runBatch("apply", _targets)
        else if (_phase === "saveRestore") _runBatch("restore", _saved)
        else if (_phase === "clear") {
            _setActive(false)
            _saved = ({})
            _targets = ({})
            if (_failure !== "") _fail(_failure)
            else _succeed("Gaming mode disabled")
        }
    }

    function toggleGamingMode() {
        if (gamingModeActive || AppConfig.stateData?.gamingMode?.active) disableGamingMode()
        else enableGamingMode()
    }

    function enableGamingMode() {
        if (busy || gamingModeActive || command.running || !AppConfig.ready || !AppConfig.stateReady) return
        if (!AppConfig.stateWritable) {
            _fail("Gaming mode could not save its state. Check state.json.")
            return
        }
        GlobalStates.closeAllPanels()
        _targets = _configuredValues()
        _saved = ({})
        _keys = Object.keys(_targets)
        _index = 0
        _failure = ""
        if (_keys.length) _readNext()
        else _saveBaseline()
    }

    function disableGamingMode() {
        if (busy || command.running || !AppConfig.stateData?.gamingMode?.active) return
        _failure = ""
        _save("saveRestore", {restoring: true})
    }

    function _readNext() {
        _phase = "read"
        _start(["hyprctl", "-j", "getoption", _keys[_index]])
    }

    function _saveBaseline() {
        _save("save", {active: true, restoring: false, session: _session,
            savedState: _saved, appliedState: _targets})
    }

    function _start(argv) {
        if (command.running) return
        _timedOut = false
        deadline.restart()
        command.command = argv
        command.running = true
    }

    function _runBatch(phase, values) {
        _phase = phase
        const parts = Object.keys(values).map(key => "keyword " + key + " " + values[key])
        if (parts.length === 0) {
            _completed(true)
            return
        }
        _start(["hyprctl", "--batch", parts.join(";")])
    }

    function _readResult(exitCode, output) {
        const key = _keys[_index]
        try {
            if (exitCode !== 0) throw new Error("getoption failed")
            const parsed = JSON.parse(output)
            const values = _safeValues({[key]: parsed.bool ?? parsed.css ?? parsed.custom ?? parsed.int ?? parsed.str})
            if (values[key] === undefined) throw new Error("invalid getoption result")
            _saved = Object.assign({}, _saved, values)
        } catch (error) {
            _fail("Gaming mode could not read " + key + ". Hyprland settings were left intact.")
            return
        }
        ++_index
        if (_index < _keys.length) _readNext()
        else _saveBaseline()
    }

    function _completed(success) {
        if (_phase === "apply") {
            if (success) {
                _setActive(true)
                _succeed("Gaming mode enabled")
            } else {
                _failure = "Gaming mode could not apply the Hyprland settings."
                _save("saveRestore", {restoring: true})
            }
        } else if (_phase === "restore") {
            if (success) {
                _setActive(false)
                _save("clear", {active: false, savedState: {}, appliedState: {}, restoring: false})
            } else {
                _fail("Gaming mode could not restore Hyprland settings. Disable it again to retry.")
            }
        }
    }

    function _setActive(active) {
        gamingModeActive = active
        Tokens.motionFrozen = active && AppConfig.gmDisableAnimations
    }

    function _succeed(message) {
        _phase = ""
        errorMessage = ""
        ToastService.info(message, 2000)
    }

    function _fail(message) {
        _phase = ""
        _revision = 0
        errorMessage = message
        ToastService.warning(message)
    }

    Process {
        id: command
        stdout: StdioCollector { id: output }
        onExited: exitCode => root._commandFinished(root._timedOut ? -1 : exitCode)
    }

    function _commandFinished(exitCode) {
        deadline.stop()
        if (_phase === "read") _readResult(exitCode, output.text)
        else _completed(exitCode === 0 && output.text.trim().split(/\s+/).every(token => token === "ok"))
    }

    Timer {
        id: deadline
        interval: 5000
        onTriggered: {
            root._timedOut = true
            if (command.running) command.signal(9)
            else root._commandFinished(-1)
        }
    }

    IpcHandler {
        target: "gaming"
        function status(): string {
            return JSON.stringify({active: root.gamingModeActive, busy: root.busy, error: root.errorMessage})
        }
    }
}
