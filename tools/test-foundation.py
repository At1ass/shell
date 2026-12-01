#!/usr/bin/env python3
"""Exercise config transactions and HTTP lifecycle in isolated Quickshell engines."""
import http.server
import json
import os
from pathlib import Path
import selectors
import shutil
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == '/slow':
            time.sleep(0.4)
        if self.path == '/error':
            self.send_response(503)
        else:
            self.send_response(200)
        self.end_headers()
        try:
            self.wfile.write(b'ok')
        except (BrokenPipeError, ConnectionResetError):
            pass

    def log_message(self, *_args):
        pass


def check_compiler_contract():
    with tempfile.TemporaryDirectory(prefix='shell-compile-test-') as temp:
        tree = Path(temp)
        (tree / 'tools').mkdir()
        (tree / 'src/features/greeter').mkdir(parents=True)
        script = tree / 'tools/compile-check.sh'
        shutil.copy2(ROOT / 'tools/compile-check.sh', script)
        valid = 'import QtQuick\nQtObject {}\n'
        (tree / 'src/features/greeter/shell.qml').write_text(valid)
        (tree / 'shell.qml').write_text(valid)
        # Packaging artifacts are not runtime sources and may be unreadable.
        artifact = tree / 'packaging/arch/pkg/broken.qml'
        artifact.parent.mkdir(parents=True)
        artifact.write_text('pragma ComponentBehavior: Bound\n' * 2 + valid)
        env = {**os.environ, 'QT_QPA_PLATFORM': 'offscreen'}
        args = ['bash', str(script), '--count']
        good = subprocess.run(args, env=env, capture_output=True, text=True, timeout=15)
        assert good.returncode == 0 and good.stdout.strip() == '0', good.stdout + good.stderr
        (tree / 'shell.qml').write_text('pragma ComponentBehavior: Bound\n' * 2 + valid)
        bad = subprocess.run(args, env=env, capture_output=True, text=True, timeout=15)
        assert bad.returncode != 0 and int(bad.stdout.strip()) > 0, bad.stdout + bad.stderr
        binaries = tree / 'bin'
        binaries.mkdir()
        fake_engine = binaries / 'qs'
        fake_engine.write_text('#!/bin/sh\nexit 0\n')
        fake_engine.chmod(0o755)
        env['PATH'] = str(binaries) + os.pathsep + os.environ['PATH']
        absent = subprocess.run(args, env=env, capture_output=True, text=True, timeout=15)
        assert absent.returncode != 0 and int(absent.stdout.strip()) > 0, absent.stdout + absent.stderr
        print('PASS: compiler completion marker, invalid root, absent probe output')


def run():
    with tempfile.TemporaryDirectory(prefix='shell-foundation-test-') as temp:
        tree = Path(temp)
        shutil.copytree(ROOT / 'src/core/config', tree / 'src/core/config')
        shutil.copytree(ROOT / 'config', tree / 'config')
        shutil.copy2(ROOT / 'src/core/services/HttpRequest.qml', tree / 'HttpRequest.qml')
        session = (ROOT / 'src/core/services/SessionMonitor.qml').read_text()
        (tree / 'SessionProbe.qml').write_text(session.replace('pragma Singleton\n', '', 1))
        binaries = tree / 'bin'
        binaries.mkdir()
        fake_bus = binaries / 'gdbus'
        fake_bus.write_text('#!' + sys.executable + "\n" + """import sys, time
if 'call' in sys.argv:
    print("(objectpath '/org/freedesktop/login1/session/own',)")
else:
    print('/org/freedesktop/login1/session/other: org.freedesktop.login1.Session.Unlock ()', flush=True)
    print('/org/freedesktop/login1/session/own: org.freedesktop.login1.Session.Lock ()', flush=True)
    print('/org/freedesktop/login1/session/own: org.freedesktop.login1.Session.Unlock ()', flush=True)
    print('/org/freedesktop/login1/session/other: org.freedesktop.login1.Manager.PrepareForSleep (false,)', flush=True)
    print('/org/freedesktop/login1: org.freedesktop.login1.Manager.PrepareForSleep (true,)', flush=True)
    print('/org/freedesktop/login1: org.freedesktop.login1.Manager.PrepareForSleep (false,)', flush=True)
    time.sleep(30)
""")
        fake_bus.chmod(0o755)
        config_home = tree / 'xdg'
        config_dir = config_home / 'quickshell'
        config_dir.mkdir(parents=True)
        config = config_dir / 'config.json'
        config.write_text('{')
        server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        probe = tree / 'probe.qml'
        probe.write_text('''import QtQuick
import Quickshell
import qs.src.core.config
QtObject {
    id: root
    property int locks: 0
    property int unlocks: 0
    property int resumes: 0
    property QtObject session: SessionProbe {
        onLockRequested: root.locks++
        onUnlockRequested: root.unlocks++
        onResumed: root.resumes++
    }
    property int httpStep: 0
    property int successes: 0
    property bool httpDone: false
    property HttpRequest request: HttpRequest {
        timeoutMs: 60
        onFailed: (message, status) => {
            if (root.httpStep === 0 && message === "Request timeout") {
                root.httpStep = 1
                request.get("BASE/error")
            } else if (root.httpStep === 1 && status === 503) {
                root.httpStep = 2
                request.get("BASE/slow")
                request.cancel()
                request.get("BASE/ok")
            } else {
                console.warn("TEST_FAIL HTTP " + message + " " + status)
                Qt.exit(1)
            }
        }
        onSucceeded: body => {
            root.successes++
            if (root.httpStep !== 2 || body !== "ok" || root.successes !== 1) {
                console.warn("TEST_FAIL unexpected HTTP response")
                Qt.exit(1)
            }
            root.httpDone = true
        }
    }
    property Timer timer: Timer {
        interval: 100
        repeat: true
        running: true
        onTriggered: {
            console.warn("TEST_STATE " + JSON.stringify({
                ready: AppConfig.ready, scale: AppConfig.motionScale,
                errors: AppConfig.configErrors, httpDone: root.httpDone,
                successes: root.successes, locks: root.locks, unlocks: root.unlocks, resumes: root.resumes
            }))
        }
    }
    Component.onCompleted: Qt.callLater(() => request.get("BASE/slow"))
}
'''.replace('BASE', f'http://127.0.0.1:{server.server_port}'))
        env = {**os.environ, 'XDG_CONFIG_HOME': str(config_home), 'QT_QPA_PLATFORM': 'offscreen', 'PATH': str(binaries) + os.pathsep + os.environ['PATH']}
        process = subprocess.Popen(['qs', '-p', str(probe)], env=env,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        selector = selectors.DefaultSelector()
        selector.register(process.stdout, selectors.EVENT_READ)

        recent = []

        def wait_for(predicate):
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                if process.poll() is not None:
                    raise AssertionError(f'Quickshell exited: {process.returncode}')
                if not selector.select(0.2):
                    continue
                line = process.stdout.readline()
                recent.append(line)
                del recent[:-20]
                if 'TEST_FAIL' in line:
                    raise AssertionError(line.strip())
                if 'TEST_STATE ' not in line:
                    continue
                state = json.loads(line.split('TEST_STATE ', 1)[1])
                if predicate(state):
                    return state
            raise AssertionError('Timed out waiting for engine state\n' + ''.join(recent))

        def replace_config(text):
            pending = config.with_suffix('.tmp')
            pending.write_text(text)
            pending.replace(config)

        try:
            wait_for(lambda s: s['ready'] and s['scale'] == 1 and bool(s['errors']))
            replace_config(json.dumps({'version': 1, 'appearance': {'motionScale': 0.7}}))
            wait_for(lambda s: s['ready'] and s['scale'] == 0.7 and not s['errors'] and s['httpDone'] and s['locks'] == 1 and s['unlocks'] == 1 and s['resumes'] == 1)
            replace_config('{')
            wait_for(lambda s: s['scale'] == 0.7 and any('Invalid JSON' in e['message'] for e in s['errors']))
            result = subprocess.run(['qs', 'ipc', '-p', str(probe), 'call', 'config', 'validate'],
                                    env=env, capture_output=True, text=True, timeout=5)
            assert 'Invalid JSON' in result.stdout, result.stdout + result.stderr
            replace_config(json.dumps({'version': 1, 'wallpaper': {'monitors': {'DP-1': {'fillMode': 999, 'typo': True}}}}))
            wait_for(lambda s: s['scale'] == 0.7 and len(s['errors']) == 2)
            replace_config('[]')
            wait_for(lambda s: s['scale'] == 0.7 and any('expected object' in e['message'] for e in s['errors']))
            replace_config(json.dumps({'version': 1, 'appearance': {'motionScale': 0.9}}))
            wait_for(lambda s: s['scale'] == 0.9 and not s['errors'] and s['successes'] == 1)
            print('PASS: config rejection/recovery, IPC diagnostics, monitor validation, HTTP timeout/error/cancel, session signal isolation')
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
            selector.close()
            server.shutdown()


def check_persistence():
    with tempfile.TemporaryDirectory(prefix='shell-persistence-') as name:
        tree = Path(name)
        shutil.copytree(ROOT / 'config', tree / 'config')
        shutil.copytree(ROOT / 'src/core/config', tree / 'src/core/config')
        services = tree / 'src/core/services'
        services.mkdir(parents=True)
        for service in ('NotificationHistory', 'GamingModeService'):
            shutil.copy2(ROOT / f'src/core/services/{service}.qml', services)
        (services / 'qmldir').write_text('module qs.src.core.services\n' + ''.join(
            f'singleton {service} 1.0 {service}.qml\n'
            for service in ('NotificationHistory', 'GamingModeService', 'GlobalStates', 'ToastService')))
        (services / 'GlobalStates.qml').write_text(
            'pragma Singleton\nimport QtQml\nQtObject { function closeAllPanels() {} }\n')
        (services / 'ToastService.qml').write_text('''pragma Singleton
import QtQml
QtObject { function info(message, duration) {} function warning(message) {} }
''')
        user_dir = tree / 'xdg/quickshell'
        user_dir.mkdir(parents=True)
        runtime = tree / 'runtime'
        runtime.mkdir(mode=0o700)
        helpers = tree / 'bin'
        helpers.mkdir()
        state = user_dir / 'state.json'
        history = user_dir / 'notification-history.json'
        config = user_dir / 'config.json'
        config.write_text(json.dumps({
            'version': 1, 'bar': {'margin': 31},
            'notifications': {'maxHistory': 3, 'popup': {'timeout': 4200}},
            'gamingMode': {'hyprland': {'disableAnimations': True, 'disableBlur': False,
                'disableShadows': False, 'gaps': 0, 'rounding': -1}}
        }))
        fake = helpers / 'hyprctl'
        fake.write_text(r'''#!/usr/bin/python3
import json
import os
from pathlib import Path
import sys
if sys.argv[1] == "-j":
    if os.environ["MODE"] == "gaming-read-failed":
        sys.exit(1)
    print(json.dumps({"bool": True} if sys.argv[3].endswith(":enabled") else {"css": "2 2 2 2"}))
else:
    state = json.loads(Path(os.environ["FIXTURE_STATE"]).read_text())["gamingMode"]
    with Path(os.environ["FIXTURE_OPERATIONS"]).open("a") as log:
        log.write(json.dumps({"command": sys.argv[2], "state": state}) + "\n")
    for command in sys.argv[2].split(";"):
        print("ok")
''')
        fake.chmod(0o755)
        env = dict(os.environ, XDG_RUNTIME_DIR=str(runtime), XDG_CONFIG_HOME=str(user_dir.parent),
                   XDG_CACHE_HOME=str(tree / 'cache'), QT_QPA_PLATFORM='offscreen',
                   PATH=str(helpers) + os.pathsep + os.environ['PATH'],
                   FIXTURE_STATE=str(state), FIXTURE_OPERATIONS=str(tree / 'operations'))
        env.pop('WAYLAND_DISPLAY', None)
        probe = tree / 'shell.qml'
        probe.write_text('''import QtQuick
import Quickshell
import qs.src.core.config
import qs.src.core.services
Scope {
    id: root
    readonly property string mode: Quickshell.env("MODE")
    property int step: 0
    Component.onDestruction: AppConfig.finishStateShutdown()
    function check(ok, text) {
        if (!ok) { console.warn("FAIL", text); Qt.exit(1); throw new Error(text) }
    }
    Timer { interval: 25; running: true; repeat: true; onTriggered: {
        if (!AppConfig.ready || !AppConfig.stateReady) return
        if (root.mode === "state-shutdown" || root.mode === "state-invalid") {
            root.check(AppConfig.stateWritable === (root.mode === "state-shutdown"), "state write guard")
            root.check(AppConfig.barWidgets.length === 11, "inherit bar widgets")
            root.check(AppConfig.notificationTimeoutNormal === 4200 && AppConfig.notificationPopupMargin === 31,
                       "preserve inherited timeout and legacy margin")
            AppConfig.updateState("timer", {status: "running"})
            AppConfig.updateState("timer", {status: "paused"})
            Qt.quit()
        } else if (root.mode === "state-empty-widgets") {
            root.check(AppConfig.barWidgets.length === 0, "explicit empty bar")
            Qt.quit()
        } else if (root.mode === "history-invalid" || root.mode === "history-limit") {
            if (!NotificationHistory._loadDone) return
            if (root.mode === "history-invalid") {
                root.check(NotificationHistory.persistenceError !== "", "history read error")
                NotificationHistory.add({notificationId:"new", timestamp:Date.now(), appName:"New"})
                NotificationHistory._persist()
            } else {
                const rows = NotificationHistory.historyList
                root.check(rows.count === 3 && rows.get(0).summary === "newest"
                    && rows.get(1).summary === "second" && rows.get(2).summary === "third", "retention before grouping")
                root.check(NotificationHistory.getGroupCount("constructor") === 1, "arbitrary group name")
                NotificationHistory._persist()
            }
            Qt.quit()
        } else if (root.step === 0) {
            root.step = 1
            GamingModeService.enableGamingMode()
        } else if (!GamingModeService.busy) {
            if (root.mode === "gaming-read-failed") {
                root.check(!GamingModeService.gamingModeActive && GamingModeService.errorMessage !== "", "getoption failure")
                Qt.quit()
            } else if (root.step === 1) {
                root.check(GamingModeService.gamingModeActive, "applied gaming mode: " + GamingModeService.errorMessage)
                root.step = 2
                GamingModeService.disableGamingMode()
            } else {
                root.check(!GamingModeService.gamingModeActive && !AppConfig.stateData.gamingMode.active,
                           "restore and clear")
                Qt.quit()
            }
        }
    }}
    Timer { interval: 7000; running: true; onTriggered: { console.warn("FAIL timeout"); Qt.exit(1) } }
}
''')

        def run_case(mode):
            result = subprocess.run(['qs', '-p', str(probe)], env=dict(env, MODE=mode),
                                    capture_output=True, text=True, timeout=9)
            output = result.stdout + result.stderr
            if result.returncode != 0 and (tree / 'operations').exists():
                output += (tree / 'operations').read_text()
            assert result.returncode == 0 and 'FAIL' not in output, output

        state.write_text('{"keep":{"marker":42}}')
        run_case('state-shutdown')
        assert json.loads(state.read_text()) == {'keep': {'marker': 42}, 'timer': {'status': 'paused'}}
        for original in ('{"keep":', '"not an object"'):
            state.write_text(original)
            run_case('state-invalid')
            assert state.read_text() == original
        config_data = json.loads(config.read_text())
        config_data['bar']['widgets'] = []
        config.write_text(json.dumps(config_data))
        run_case('state-empty-widgets')
        for original in ('{"notifications": [', '{"notifications": [null]}'):
            history.write_text(original)
            run_case('history-invalid')
            assert history.read_text() == original
        now = int(time.time() * 1000)
        rows = [dict(notificationId=str(index), summary=title, appName=app, timestamp=now-index)
                for index, (title, app) in enumerate((
                    ('newest', 'constructor'), ('second', 'B'), ('third', 'C'), ('oldest', 'constructor')))]
        history.write_text(json.dumps({'notifications': rows}))
        run_case('history-limit')
        assert [row['summary'] for row in json.loads(history.read_text())['notifications']] == ['newest', 'second', 'third']
        state.write_text('{}')
        run_case('gaming-read-failed')
        assert not (tree / 'operations').exists()
        run_case('gaming-success')
        apply, restore = map(json.loads, (tree / 'operations').read_text().splitlines())
        assert apply['state']['savedState'] == {
            'animations:enabled': 'true', 'general:gaps_in': '2 2 2 2', 'general:gaps_out': '2 2 2 2'}
        assert apply['command'] == 'keyword animations:enabled false;keyword general:gaps_in 0;keyword general:gaps_out 0'
        assert restore['state']['restoring']
        assert restore['command'] == ('keyword animations:enabled true;'
                                      'keyword general:gaps_in 2 2 2 2;keyword general:gaps_out 2 2 2 2')
        assert json.loads(state.read_text())['gamingMode']['savedState'] == {}
        print('PASS: state shutdown, corrupt file preservation, config inheritance, history retention and Gaming Mode recovery')


if __name__ == '__main__':
    check_compiler_contract()
    run()
    check_persistence()
