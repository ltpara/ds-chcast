import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:chast_viewer/pages/session_page.dart';
import 'package:chast_viewer/stream_prefs.dart';
import 'package:chast_viewer/target.dart';
import 'package:chast_viewer/trust_store.dart';
import 'package:chast_viewer/view_prefs.dart';
import 'package:chast_viewer/viewer_bridge.dart';
import 'package:chast_viewer/widgets/remote_toolbar.dart';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

const _first = ConnectTarget('127.0.0.1', 1);
const _second = ConnectTarget('127.0.0.1', 2);
const _mode = ViewerDisplayMode(width: 800, height: 600, refresh: 60);
const _commands = {
  'switchDisplay',
  'setDisplayFollow',
  'setDisplayMode',
  'controlDisplays',
  'captureDisplays',
  'openDisplayWindow',
};

class _DisplayFixture {
  final target = ValueNotifier(_first);
  final calls = <MethodCall>[];
  final pending = <String, Completer<Object?>>{};
  final replies = <Completer<Object?>>[];
  int starts = 0;
  String state = 'streaming';
  bool input = true;
  Map<String, Object> recovery = {};
  int follow = 0;
  int output = 0;
  int modeLists = 1;
  int topologyRevision = 0;
  int modesTopologyRevision = 0;
  int modesRequestId = 0;
  int modeRequestId = 0;
  int modeIndex = 0;
  int modeCode = 0;
  int modeChanges = 0;
  int modeFailures = 0;
  int followRequestId = 0;
  int? followRequestFlags;
  int? followRequestCode;
  int followResults = 0;
  int followCode = 0;
  int followNotifications = 0;
  bool modeAvailable = true;
  int request = 0;
  int switchCalls = 0;
  int switchRequestId = 0;
  int switchIndex = 0;
  int switchCode = 0;
  int switchSuccesses = 0;
  int switchFailures = 0;
  final selected = <int>[];

  RemoteToolbar toolbar(WidgetTester tester) =>
      tester.widget<RemoteToolbar>(find.byType(RemoteToolbar));

  Iterable<MethodCall> sent(String method) =>
      calls.where((call) => call.method == method);

  Future<void> open(WidgetTester tester) async {
    final dir = Directory.systemTemp.createTempSync('chast-display-owner-');
    final pin = 'A' * 64;
    final trust = File('${dir.path}/trust.json')
      ..writeAsStringSync(
        jsonEncode({_first.trustKey: pin, _second.trustKey: pin}),
      );
    StreamPreferences.configPathOverride = '${dir.path}/ui.json';
    ViewPreferences.configPathOverride = '${dir.path}/ui.json';
    final messenger = tester.binding.defaultBinaryMessenger;
    const native = MethodChannel('chast/viewer');
    const gpu = MethodChannel('flutter_gpu_texture_renderer');
    final textures = <int>{};
    var texture = 0;
    messenger.setMockMethodCallHandler(gpu, (call) async {
      if (call.method == 'registerTexture') {
        textures.add(++texture);
        return texture;
      }
      if (call.method == 'unregisterTexture') {
        textures.remove((call.arguments as Map)['id']);
      }
      return 1;
    });
    messenger.setMockMethodCallHandler(native, (call) async {
      calls.add(call);
      final reply = pending.remove(call.method);
      if (reply != null) return await reply.future;
      switch (call.method) {
        case 'start':
          ++starts;
          state = 'streaming';
          selected.clear();
          request = 0;
          return null;
        case 'status':
          return {
            'state': state,
            'width': 640,
            'height': 480,
            'sourceWidth': 640,
            'sourceHeight': 480,
            'originX': output * 640,
            'published': 1,
            'inputEnabled': input,
            ...recovery,
            'permissions': input
                ? ViewerPermission.input | ViewerPermission.privacyMode
                : 0,
            'serverFingerprint': pin,
            'displayFollowFlags': follow,
            'displayFollowRequestId': followRequestId,
            'displayFollowRequestFlags': followRequestFlags ?? follow,
            'displayFollowRequestCode': followRequestCode ?? followCode,
            'displayFollowRequestError': 'follow refused',
            'displayFollowResults': followResults,
            'displayFollowCode': followCode,
            'displayFollowNotifications': followNotifications,
            'displayFollowError': followCode == 0 ? '' : 'follow refused',
            'displayModeRequestId': modeRequestId,
            'displayModeIndex': modeIndex,
            'displayModeCode': modeCode,
            'displayModeChanges': modeChanges,
            'displayModeFailures': modeFailures,
            'displayModeError': modeCode == 0 ? '' : 'mode refused',
            'displayModesRequestId': modesRequestId,
            'displayTopologyRevision': topologyRevision,
            'displayModesTopologyRevision': modesTopologyRevision,
            'displaySwitchRequestId': switchRequestId,
            'displaySwitchIndex': switchIndex,
            'displaySwitchCode': switchCode,
            'displaySwitches': switchSuccesses,
            'displaySwitchFailures': switchFailures,
            'displaySwitchError': switchCode == 0
                ? ''
                : 'delayed display refusal',
            'displayModesDisplay': output,
            'displayModeLists': modeLists,
            'displayModes': modeAvailable
                ? [
                    {'width': 800, 'height': 600, 'refresh': 60},
                  ]
                : [],
            'displayControlSupported': true,
            'displayControlManaged': true,
            'displayControlOutputs': [
              {'id': 1, 'active': true},
            ],
            'displays': [
              for (var i = 0; i < 2; ++i)
                {
                  'name': 'DISPLAY$i',
                  'left': i * 640,
                  'top': 0,
                  'right': (i + 1) * 640,
                  'bottom': 480,
                  'primary': i == 0,
                },
            ],
          };
        case 'captureDisplays':
          final args = call.arguments as Map;
          request = args['requestId'] as int;
          selected
            ..clear()
            ..addAll((args['set'] as List).cast<int>());
          return true;
        case 'displayStreams':
          return {
            'active': request > 0,
            'requestId': request,
            'results': request,
            'streams': [
              for (final index in selected)
                {
                  'streamId': 10 + index,
                  'displayIndex': index,
                  'width': 640,
                  'height': 480,
                  'sourceWidth': 640,
                  'sourceHeight': 480,
                  'originX': index * 640,
                  'originY': 0,
                  'published': 1,
                  'bound': true,
                  'ready': true,
                },
            ],
          };
        case 'takeDisplayCursors':
        case 'takeCompletedFiles':
          return <Object>[];
        case 'loadPassword':
          return '';
        case 'refreshRemoteCursor':
          return false;
        case 'switchDisplay':
          ++switchCalls;
          return true;
        case 'setDisplayFollow':
        case 'setDisplayMode':
        case 'controlDisplays':
        case 'requestDisplayModes':
        case 'bindDisplayOutput':
        case 'openDisplayWindow':
        case 'setKeyCapture':
          return true;
        default:
          return null;
      }
    });
    addTearDown(() async {
      for (final reply in replies) {
        if (!reply.isCompleted) reply.complete(null);
      }
      await tester.pump();
      await tester.pumpWidget(const SizedBox.shrink());
      for (var i = 0; i < 100; ++i) {
        await tester.runAsync(
          () => Future<void>.delayed(const Duration(milliseconds: 20)),
        );
        await tester.pump();
        if (i >= 4 && textures.isEmpty) break;
      }
      await tester.pump();
      expect(textures, isEmpty);
      messenger.setMockMethodCallHandler(native, null);
      messenger.setMockMethodCallHandler(gpu, null);
      StreamPreferences.configPathOverride = null;
      ViewPreferences.configPathOverride = null;
      target.dispose();
      dir.deleteSync(recursive: true);
    });
    await tester.pumpWidget(
      MaterialApp(
        home: ValueListenableBuilder<ConnectTarget>(
          valueListenable: target,
          builder: (_, value, _) => SessionPage(
            target: value,
            trustStore: TrustStore(file: trust),
          ),
        ),
      ),
    );
    await waitForStart(tester, 1);
  }

  Future<void> waitForStart(WidgetTester tester, int expected) async {
    for (var i = 0; i < 100 && starts < expected; ++i) {
      await tester.runAsync(
        () => Future<void>.delayed(const Duration(milliseconds: 20)),
      );
      await tester.pump();
    }
    expect(starts, expected);
    await poll(tester);
  }

  Future<void> poll(WidgetTester tester) async {
    await tester.pump(const Duration(milliseconds: 300));
    await tester.pump();
  }

  Future<void> change(WidgetTester tester, String kind) async {
    if (kind == 'reconnect') {
      state = 'ended';
      await poll(tester);
      tester
          .widget<FilledButton>(
            find.ancestor(
              of: find.text('重新连接'),
              matching: find.byType(FilledButton),
            ),
          )
          .onPressed!();
    } else {
      target.value = _second;
    }
    await tester.pump();
    if (kind == 'pending stop') return;
    await waitForStart(tester, 2);
    if (kind == 'return') {
      target.value = _first;
      await tester.pump();
      await waitForStart(tester, 3);
    }
  }

  Completer<Object?> delay(String method) {
    final reply = Completer<Object?>();
    replies.add(reply);
    pending[method] = reply;
    return reply;
  }

  void command(RemoteToolbar bar, String kind) {
    switch (kind) {
      case 'switch':
        bar.onSelectDisplay(1);
      case 'follow':
        bar.onToggleFollowCursor();
      case 'mode':
        bar.onSelectMode(_mode);
      case 'query':
        bar.onControlDisplays!(0, 0);
      case 'virtual':
        bar.onToggleVirtualDisplay!(1, false);
      case 'independent':
        bar.onIndependentDisplays!();
      case 'window':
        bar.onOpenDisplayWindow!(1);
      default:
        throw StateError(kind);
    }
  }
}

void main() {
  testWidgets('privacy release preserves a successful host explanation', (
    tester,
  ) async {
    final fixture = _DisplayFixture();
    await fixture.open(tester);
    fixture.recovery = {
      'privacyUpdates': 1,
      'privacyCode': 0,
      'privacyEnabled': false,
      'privacyError': '已保留操作员的显示更改',
    };
    await fixture.poll(tester);
    expect(find.text('隐私模式已关闭：已保留操作员的显示更改'), findsOneWidget);
    expect(find.text('隐私模式已关闭：主机本地画面已恢复'), findsNothing);
  });
  testWidgets('layout release does not discard a successful explanation', (
    tester,
  ) async {
    final fixture = _DisplayFixture();
    await fixture.open(tester);
    fixture.recovery = {
      'displayControlUpdates': 1,
      'displayControlCode': 0,
      'displayControlError': '已保留操作员的显示更改',
    };
    await fixture.poll(tester);
    expect(find.text('显示布局操作已结束：已保留操作员的显示更改'), findsOneWidget);
    expect(find.textContaining('显示设置未应用'), findsNothing);
  });
  testWidgets('ordinary successful layout status remains quiet', (
    tester,
  ) async {
    final fixture = _DisplayFixture();
    await fixture.open(tester);
    fixture.recovery = {'displayControlUpdates': 1, 'displayControlCode': 0};
    await fixture.poll(tester);
    expect(find.byType(SnackBar), findsNothing);
  });
  testWidgets('disconnected session does not show late layout explanations', (
    tester,
  ) async {
    final fixture = _DisplayFixture();
    await fixture.open(tester);
    fixture.state = 'ended';
    fixture.recovery = {
      'displayControlUpdates': 1,
      'displayControlCode': 0,
      'displayControlError': '已保留操作员的显示更改',
      'privacyUpdates': 1,
      'privacyCode': 0,
      'privacyError': '已保留操作员的显示更改',
    };
    await fixture.poll(tester);
    expect(find.textContaining('已保留操作员的显示更改'), findsNothing);
  });
  testWidgets('session shows live host recovery and clears it on disconnect', (
    tester,
  ) async {
    final fixture = _DisplayFixture();
    await fixture.open(tester);
    fixture.recovery = {
      'displayRecoveryReceived': true,
      'displayRecoveryPending': 1,
      'displayOccupancyKnown': true,
      'displayRecoveryError': 'driver refused restore',
      'displayTopologyPending': 1,
      'displayTopologyError': 'topology guardian is retrying',
      'displayTopologyRestored': 1,
      'displayTopologySkipped': 1,
    };
    await tester.pump(const Duration(milliseconds: 600));
    await tester.pump();
    expect(find.text('主机仍有 2 项显示恢复未完成'), findsOneWidget);
    expect(find.text('显示布局：topology guardian is retrying'), findsOneWidget);
    fixture.recovery.addAll({
      'filePhase': ViewerFilePhase.sending,
      'fileName': 'recovery-upload.bin',
      'downloadPhase': ViewerFilePhase.sending,
      'downloadName': 'recovery-download.bin',
    });
    await tester.pump(const Duration(milliseconds: 600));
    await tester.pump();
    final notice = tester.getRect(
      find.byKey(const Key('display-recovery-notice')),
    );
    expect(find.text('recovery-upload.bin'), findsOneWidget);
    expect(find.text('recovery-download.bin'), findsOneWidget);
    expect(
      notice.bottom,
      lessThan(tester.getTopLeft(find.text('recovery-download.bin')).dy),
    );
    expect(tester.takeException(), isNull);
    fixture.state = 'ended';
    await tester.pump(const Duration(milliseconds: 600));
    await tester.pump();
    expect(find.byKey(const Key('display-recovery-notice')), findsNothing);
  });
  testWidgets(
    'early host refusal cannot reset manual display on slow method return',
    (tester) async {
      final fixture = _DisplayFixture();
      await fixture.open(tester);
      fixture.toolbar(tester).onSelectDisplay(1);
      await tester.pump();
      fixture
        ..switchRequestId =
            (fixture.sent('switchDisplay').last.arguments as Map)['requestId']
                as int
        ..switchIndex = 1
        ..switchSuccesses = 1;
      await fixture.poll(tester);
      expect(fixture.toolbar(tester).activeDisplay, 1);
      final reply = fixture.delay('setDisplayFollow');
      fixture.toolbar(tester).onToggleFollowCursor();
      await tester.pump();
      fixture
        ..followRequestId =
            (fixture.sent('setDisplayFollow').last.arguments
                    as Map)['requestId']
                as int
        ..followRequestCode = 1
        ..followCode = 1
        ..followResults = 1;
      await fixture.poll(tester);
      reply.complete(true);
      await tester.pump();
      expect(fixture.toolbar(tester).activeDisplay, 1);
    },
  );
  for (final kind in ['switch', 'independent', 'window']) {
    testWidgets(
      '$kind remains available after pending follow loses permission',
      (tester) async {
        final fixture = _DisplayFixture();
        await fixture.open(tester);
        fixture.toolbar(tester).onToggleFollowCursor();
        await tester.pump();
        fixture.input = false;
        await fixture.poll(tester);
        fixture.command(fixture.toolbar(tester), kind);
        await tester.pump();
        expect(fixture.sent('setDisplayFollow'), hasLength(1));
        expect(
          fixture.sent(kind == 'switch' ? 'switchDisplay' : 'captureDisplays'),
          hasLength(1),
        );
        if (kind == 'window') {
          expect(fixture.sent('openDisplayWindow'), hasLength(1));
        }
      },
    );
  }
  for (final kind in ['switch', 'independent', 'window']) {
    for (final end in [
      'refusal',
      'timeout',
      'replacement',
      'permission',
      'topology',
      'new follow',
    ]) {
      testWidgets('$kind host follow barrier cancels on $end', (tester) async {
        final fixture = _DisplayFixture()..follow = ViewerDisplayFollow.cursor;
        await fixture.open(tester);
        fixture.command(fixture.toolbar(tester), kind);
        await tester.pump();
        final id =
            (fixture.sent('setDisplayFollow').last.arguments
                    as Map)['requestId']
                as int;
        switch (end) {
          case 'refusal':
            fixture
              ..followRequestId = id
              ..followRequestCode = 1
              ..followRequestFlags = 1
              ..followCode = 0
              ..follow = 0
              ..followResults = 2
              ..followNotifications = 1;
          case 'timeout':
            await tester.pump(const Duration(seconds: 11));
            expect(find.text('设置跟随超时，请重试'), findsOneWidget);
          case 'replacement':
            fixture.follow = 0;
            await fixture.change(tester, 'replacement');
          case 'permission':
            fixture.input = false;
          case 'topology':
            fixture.topologyRevision++;
          case 'new follow':
            fixture.toolbar(tester).onToggleFollowWindow();
            await tester.pump();
        }
        await fixture.poll(tester);
        if (end != 'refusal') {
          fixture
            ..followRequestId = id
            ..followRequestCode = 0
            ..followRequestFlags = 0
            ..follow = 0
            ..followResults = fixture.followResults + 1;
          await fixture.poll(tester);
        }
        expect(fixture.sent('switchDisplay'), isEmpty);
        expect(fixture.sent('captureDisplays'), isEmpty);
        expect(fixture.sent('openDisplayWindow'), isEmpty);
      });
    }
  }

  testWidgets(
    'timed out enable still requires confirmed disable before manual choice',
    (tester) async {
      final fixture = _DisplayFixture();
      await fixture.open(tester);
      fixture.toolbar(tester).onToggleFollowCursor();
      await tester.pump();
      await tester.pump(const Duration(seconds: 11));
      expect(fixture.toolbar(tester).followCursor, isFalse);
      fixture.toolbar(tester).onSelectDisplay(1);
      await tester.pump();
      expect(fixture.sent('setDisplayFollow'), hasLength(2));
      expect(fixture.sent('switchDisplay'), isEmpty);
      fixture
        ..followRequestId =
            (fixture.sent('setDisplayFollow').last.arguments
                    as Map)['requestId']
                as int
        ..followResults = 1;
      await fixture.poll(tester);
      expect(fixture.sent('switchDisplay'), hasLength(1));
    },
  );

  testWidgets(
    'follow acknowledgement received before method return releases barrier',
    (tester) async {
      final fixture = _DisplayFixture()..follow = ViewerDisplayFollow.cursor;
      await fixture.open(tester);
      final reply = fixture.delay('setDisplayFollow');
      fixture.toolbar(tester).onSelectDisplay(1);
      await tester.pump();
      fixture
        ..followRequestId =
            (fixture.sent('setDisplayFollow').last.arguments
                    as Map)['requestId']
                as int
        ..follow = 0
        ..followResults = 1;
      await fixture.poll(tester);
      expect(fixture.sent('switchDisplay'), isEmpty);
      reply.complete(true);
      await tester.pump();
      expect(fixture.sent('switchDisplay'), hasLength(1));
    },
  );
  for (final kind in ['switch', 'independent', 'window']) {
    testWidgets('$kind waits for host follow acknowledgement', (tester) async {
      final fixture = _DisplayFixture()..follow = ViewerDisplayFollow.cursor;
      await fixture.open(tester);
      fixture.command(fixture.toolbar(tester), kind);
      await tester.pump();
      final first =
          (fixture.sent('setDisplayFollow').last.arguments as Map)['requestId']
              as int;
      expect(
        fixture.calls.where(
          (call) =>
              _commands.contains(call.method) &&
              call.method != 'setDisplayFollow',
        ),
        isEmpty,
      );
      fixture
        ..follow = 0
        ..followNotifications = 1
        ..followResults = 1;
      await fixture.poll(tester);
      expect(
        fixture.calls.where(
          (call) =>
              _commands.contains(call.method) &&
              call.method != 'setDisplayFollow',
        ),
        isEmpty,
      );
      fixture
        ..followRequestId = first
        ..followResults = 2;
      await fixture.poll(tester);
      expect(
        fixture.sent(kind == 'switch' ? 'switchDisplay' : 'captureDisplays'),
        hasLength(1),
      );
      if (kind == 'window') {
        expect(fixture.sent('openDisplayWindow'), hasLength(1));
      }
    });
  }

  testWidgets('old host notification preserves newer local follow intent', (
    tester,
  ) async {
    final fixture = _DisplayFixture();
    await fixture.open(tester);
    fixture.toolbar(tester).onToggleFollowCursor();
    await tester.pump();
    fixture
      ..followNotifications = 1
      ..followResults = 1
      ..followCode = 1;
    await fixture.poll(tester);
    expect(fixture.toolbar(tester).followCursor, isTrue);
    expect(find.byType(SnackBar), findsNothing);
    fixture.toolbar(tester).onToggleFollowWindow();
    await tester.pump();
    final args = fixture.sent('setDisplayFollow').last.arguments as Map;
    expect(args['cursor'], isTrue);
    expect(args['window'], isTrue);
  });

  testWidgets('rapid manual choices wait for newest follow acknowledgement', (
    tester,
  ) async {
    final fixture = _DisplayFixture()..follow = ViewerDisplayFollow.cursor;
    await fixture.open(tester);
    fixture.toolbar(tester).onSelectDisplay(1);
    await tester.pump();
    final old =
        (fixture.sent('setDisplayFollow').last.arguments as Map)['requestId']
            as int;
    fixture.toolbar(tester).onSelectDisplay(kViewerDisplayAuto);
    await tester.pump();
    expect(fixture.sent('setDisplayFollow'), hasLength(2));
    final latest =
        (fixture.sent('setDisplayFollow').last.arguments as Map)['requestId']
            as int;
    fixture
      ..follow = 0
      ..followRequestId = old
      ..followResults = 1;
    await fixture.poll(tester);
    expect(fixture.sent('switchDisplay'), isEmpty);
    fixture
      ..followRequestId = latest
      ..followResults = 2;
    await fixture.poll(tester);
    expect(fixture.sent('switchDisplay'), hasLength(1));
    expect(
      (fixture.sent('switchDisplay').single.arguments as Map)['display'],
      kViewerDisplayAuto,
    );
  });
  for (final command in ['switch', 'mode', 'independent', 'window']) {
    testWidgets('topology change invalidates an open $command menu', (
      tester,
    ) async {
      final fixture = _DisplayFixture();
      await fixture.open(tester);
      final old = fixture.toolbar(tester);
      fixture.topologyRevision = 1;
      await fixture.poll(tester);
      fixture.calls.clear();
      fixture.command(old, command);
      await tester.pump();
      expect(
        fixture.calls.where((call) => _commands.contains(call.method)),
        isEmpty,
      );
    });
  }
  testWidgets('topology change invalidates cached display modes', (
    tester,
  ) async {
    final fixture = _DisplayFixture();
    await fixture.open(tester);
    expect(fixture.toolbar(tester).modes, isNotEmpty);
    fixture.topologyRevision = 1;
    await fixture.poll(tester);
    expect(fixture.toolbar(tester).modes, isEmpty);
    expect(fixture.sent('requestDisplayModes'), isNotEmpty);
    final query = fixture.sent('requestDisplayModes').last.arguments as Map;
    expect(query['topologyRevision'], 1);
    fixture
      ..modesRequestId = query['requestId'] as int
      ..modesTopologyRevision = 1
      ..modeLists = 2;
    await fixture.poll(tester);
    expect(fixture.toolbar(tester).modes, isNotEmpty);
    fixture.toolbar(tester).onSelectMode(_mode);
    await tester.pump();
    expect(
      (fixture.sent('setDisplayMode').last.arguments
          as Map)['topologyRevision'],
      1,
    );
  });

  for (final command in ['switch', 'independent', 'window']) {
    testWidgets('$command waiting for follow reset rejects changed topology', (
      tester,
    ) async {
      final fixture = _DisplayFixture()..follow = ViewerDisplayFollow.cursor;
      await fixture.open(tester);
      final reply = fixture.delay('setDisplayFollow');
      fixture.command(fixture.toolbar(tester), command);
      await tester.pump();
      fixture.topologyRevision = 1;
      await fixture.poll(tester);
      fixture.calls.clear();
      reply.complete(true);
      await tester.pump();
      expect(
        fixture.calls.where((call) => _commands.contains(call.method)),
        isEmpty,
      );
    });
  }

  testWidgets(
    'old follow reply cannot settle a newer toggle but host notification can',
    (tester) async {
      final fixture = _DisplayFixture();
      await fixture.open(tester);
      fixture.toolbar(tester).onToggleFollowCursor();
      await tester.pump();
      fixture.toolbar(tester).onToggleFollowWindow();
      await tester.pump();
      final sent = fixture.sent('setDisplayFollow').toList();
      final old = (sent.first.arguments as Map)['requestId'] as int;
      final latest = (sent.last.arguments as Map)['requestId'] as int;
      expect(latest, greaterThan(old));
      fixture
        ..followRequestId = old
        ..followResults = 1
        ..followCode = 1;
      await fixture.poll(tester);
      expect(fixture.toolbar(tester).followCursor, isTrue);
      expect(fixture.toolbar(tester).followWindow, isTrue);
      expect(find.byType(SnackBar), findsNothing);
      fixture
        ..followRequestId = latest
        ..followResults = 2
        ..followCode = 0
        ..follow = ViewerDisplayFollow.cursor | ViewerDisplayFollow.window;
      await fixture.poll(tester);
      expect(fixture.toolbar(tester).followWindow, isTrue);
      fixture
        ..followNotifications = 1
        ..followResults = 3
        ..follow = 0
        ..followCode = 1;
      await fixture.poll(tester);
      expect(fixture.toolbar(tester).followCursor, isFalse);
      expect(fixture.toolbar(tester).followWindow, isFalse);
      expect(find.byType(SnackBar), findsOneWidget);
    },
  );

  testWidgets(
    'current follow refusal and permission loss clear optimistic toggles',
    (tester) async {
      final fixture = _DisplayFixture();
      await fixture.open(tester);
      fixture.toolbar(tester).onToggleFollowCursor();
      await tester.pump();
      fixture
        ..followRequestId =
            (fixture.sent('setDisplayFollow').last.arguments
                    as Map)['requestId']
                as int
        ..followResults = 1
        ..followCode = 1;
      await fixture.poll(tester);
      expect(fixture.toolbar(tester).followCursor, isFalse);
      expect(find.byType(SnackBar), findsOneWidget);
      fixture.toolbar(tester).onToggleFollowCursor();
      await tester.pump();
      expect(fixture.toolbar(tester).followCursor, isTrue);
      fixture.input = false;
      await fixture.poll(tester);
      expect(fixture.toolbar(tester).followCursor, isFalse);
    },
  );

  testWidgets('mode replies require both current caller id and target', (
    tester,
  ) async {
    final fixture = _DisplayFixture();
    await fixture.open(tester);
    fixture.toolbar(tester).onSelectMode(_mode);
    await tester.pump();
    fixture.toolbar(tester).onSelectMode(_mode);
    await tester.pump();
    final sent = fixture.sent('setDisplayMode').toList();
    fixture
      ..modeRequestId = (sent.first.arguments as Map)['requestId'] as int
      ..modeFailures = 1
      ..modeCode = 2;
    await fixture.poll(tester);
    expect(find.byType(SnackBar), findsNothing);
    fixture
      ..modeRequestId = (sent.last.arguments as Map)['requestId'] as int
      ..modeIndex = 1
      ..modeFailures = 2;
    await fixture.poll(tester);
    expect(find.byType(SnackBar), findsNothing);
    fixture
      ..modeIndex = 0
      ..modeFailures = 3;
    await fixture.poll(tester);
    expect(find.byType(SnackBar), findsOneWidget);
  });

  testWidgets('successful mode refresh waits for its own list query', (
    tester,
  ) async {
    final fixture = _DisplayFixture();
    await fixture.open(tester);
    fixture.toolbar(tester).onSelectMode(_mode);
    await tester.pump();
    fixture
      ..modeRequestId =
          (fixture.sent('setDisplayMode').last.arguments as Map)['requestId']
              as int
      ..modeChanges = 1;
    await fixture.poll(tester);
    final query = fixture.sent('requestDisplayModes').last.arguments as Map;
    fixture
      ..modeLists = 2
      ..modesRequestId = 0;
    await fixture.poll(tester);
    // The product retry throttle uses DateTime.now rather than the widget clock.
    await tester.runAsync(
      () => Future<void>.delayed(const Duration(milliseconds: 2100)),
    );
    await fixture.poll(tester);
    final latest = fixture.sent('requestDisplayModes').last.arguments as Map;
    expect(latest['requestId'], greaterThan(query['requestId'] as int));
    fixture
      ..modeLists = 3
      ..modesRequestId = latest['requestId'] as int;
    await fixture.poll(tester);
    final count = fixture.sent('requestDisplayModes').length;
    await tester.runAsync(
      () => Future<void>.delayed(const Duration(milliseconds: 2100)),
    );
    await fixture.poll(tester);
    expect(fixture.sent('requestDisplayModes'), hasLength(count));
  });

  testWidgets('rapid follow toggles express the newest desired flags', (
    tester,
  ) async {
    final fixture = _DisplayFixture();
    await fixture.open(tester);
    fixture.toolbar(tester).onToggleFollowCursor();
    await tester.pump();
    fixture.toolbar(tester).onToggleFollowCursor();
    await tester.pump();
    final sent = fixture.sent('setDisplayFollow').toList();
    expect(sent, hasLength(2));
    expect((sent.first.arguments as Map)['cursor'], isTrue);
    expect((sent.last.arguments as Map)['cursor'], isFalse);
    expect(fixture.toolbar(tester).followCursor, isFalse);
  });

  testWidgets(
    'late local mode refusal does not interrupt a newer mode request',
    (tester) async {
      final fixture = _DisplayFixture();
      await fixture.open(tester);
      final first = fixture.delay('setDisplayMode');
      fixture.toolbar(tester).onSelectMode(_mode);
      await tester.pump();
      fixture.toolbar(tester).onSelectMode(_mode);
      await tester.pump();
      expect(fixture.sent('setDisplayMode'), hasLength(2));
      first.complete(false);
      await tester.pump();
      expect(find.byType(SnackBar), findsNothing);
    },
  );

  testWidgets(
    'a matching success settles only once and survives old snapshots',
    (tester) async {
      final fixture = _DisplayFixture();
      await fixture.open(tester);
      fixture.toolbar(tester).onSelectDisplay(1);
      await tester.pump();
      final args = fixture.sent('switchDisplay').single.arguments as Map;
      expect(args['display'], 1);
      expect(args['requestId'], greaterThan(0));
      fixture
        ..switchRequestId = args['requestId'] as int
        ..switchIndex = 1
        ..switchCode = 0
        ..switchSuccesses = 1;
      await fixture.poll(tester);
      expect(fixture.toolbar(tester).activeDisplay, 1);
      expect(find.byType(SnackBar), findsNothing);
      fixture
        ..switchCode = 1
        ..switchFailures = 1;
      await fixture.poll(tester);
      expect(fixture.toolbar(tester).activeDisplay, 1);
      expect(find.byType(SnackBar), findsNothing);
      fixture.toolbar(tester).onSelectDisplay(0);
      await tester.pump();
      await fixture.poll(tester);
      expect(fixture.toolbar(tester).activeDisplay, 0);
      expect(find.byType(SnackBar), findsNothing);
    },
  );

  for (final failed in [false, true]) {
    for (final repeated in [false, true]) {
      testWidgets(
        'switch reply belongs to its request failed=$failed repeated=$repeated',
        (tester) async {
          final fixture = _DisplayFixture();
          await fixture.open(tester);
          fixture.toolbar(tester).onSelectDisplay(1);
          await tester.pump();
          fixture.toolbar(tester).onSelectDisplay(kViewerDisplayAuto);
          await tester.pump();
          if (repeated) {
            fixture.toolbar(tester).onSelectDisplay(1);
            await tester.pump();
          }
          final latest = repeated ? 1 : kViewerDisplayAuto;
          fixture
            ..switchRequestId = 1
            ..switchIndex = 1
            ..switchCode = failed ? 1 : 0
            ..switchFailures = failed ? 1 : 0
            ..switchSuccesses = failed ? 0 : 1;
          await fixture.poll(tester);
          expect(fixture.toolbar(tester).activeDisplay, latest);
          expect(find.byType(SnackBar), findsNothing);
          fixture
            ..switchRequestId = repeated ? 3 : 2
            ..switchIndex = latest
            ..switchCode = 1
            ..switchFailures = failed ? 2 : 1;
          await fixture.poll(tester);
          expect(fixture.toolbar(tester).activeDisplay, 0);
          expect(find.byType(SnackBar), findsOneWidget);
        },
      );
    }
  }
  for (final change in ['replacement', 'return', 'reconnect', 'pending stop']) {
    for (final kind in [
      'switch',
      'follow',
      'mode',
      'query',
      'virtual',
      'independent',
      'window',
    ]) {
      testWidgets('old $kind callback is inert after $change', (tester) async {
        final fixture = _DisplayFixture();
        await fixture.open(tester);
        final old = fixture.toolbar(tester);
        final stop = change == 'pending stop' ? fixture.delay('stop') : null;
        await fixture.change(tester, change);
        fixture.calls.clear();
        fixture.command(old, kind);
        await tester.pump();
        expect(
          fixture.calls.where((call) => _commands.contains(call.method)),
          isEmpty,
        );
        stop?.complete(null);
        if (stop != null) await fixture.waitForStart(tester, 2);
      });
    }
  }

  for (final change in ['replacement', 'reconnect', 'pending stop']) {
    for (final entry in {
      'switch': 'switchDisplay',
      'follow': 'setDisplayFollow',
      'mode': 'setDisplayMode',
      'query': 'controlDisplays',
      'window': 'openDisplayWindow',
    }.entries) {
      testWidgets('late ${entry.key} failure cannot affect $change', (
        tester,
      ) async {
        final fixture = _DisplayFixture();
        await fixture.open(tester);
        final reply = fixture.delay(entry.value);
        fixture.command(fixture.toolbar(tester), entry.key);
        await tester.pump();
        expect(fixture.sent(entry.value), hasLength(1));
        final stop = change == 'pending stop' ? fixture.delay('stop') : null;
        await fixture.change(tester, change);
        final starts = fixture.starts;
        fixture.calls.clear();
        reply.complete(false);
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 150));
        expect(fixture.starts, starts);
        expect(find.byType(SnackBar), findsNothing);
        if (stop != null) {
          stop.complete(null);
          await fixture.waitForStart(tester, 2);
        }
        expect(
          fixture.toolbar(tester).activeDisplay,
          entry.key == 'window' && change == 'reconnect'
              ? kViewerDisplayAuto
              : 0,
        );
      });
    }
  }

  for (final kind in ['switch', 'independent', 'window']) {
    testWidgets('$kind cannot continue a follow reset on a replacement', (
      tester,
    ) async {
      final fixture = _DisplayFixture()..follow = ViewerDisplayFollow.cursor;
      await fixture.open(tester);
      final reply = fixture.delay('setDisplayFollow');
      fixture.command(fixture.toolbar(tester), kind);
      await tester.pump();
      expect(fixture.sent('setDisplayFollow'), hasLength(1));
      fixture.follow = 0;
      await fixture.change(tester, 'replacement');
      fixture.calls.clear();
      reply.complete(true);
      await tester.pump();
      expect(
        fixture.calls.where((call) => _commands.contains(call.method)),
        isEmpty,
      );
      expect(find.byType(SnackBar), findsNothing);
    });
  }

  testWidgets('failed follow reset prevents a conflicting manual switch', (
    tester,
  ) async {
    final fixture = _DisplayFixture()..follow = ViewerDisplayFollow.cursor;
    await fixture.open(tester);
    final reply = fixture.delay('setDisplayFollow');
    fixture.toolbar(tester).onSelectDisplay(1);
    await tester.pump();
    reply.complete(false);
    await tester.pump();
    expect(fixture.sent('switchDisplay'), isEmpty);
    expect(fixture.toolbar(tester).activeDisplay, 0);
  });

  testWidgets('a late switch failure cannot replace a newer choice', (
    tester,
  ) async {
    final fixture = _DisplayFixture();
    await fixture.open(tester);
    final reply = fixture.delay('switchDisplay');
    fixture.toolbar(tester).onSelectDisplay(1);
    await tester.pump();
    fixture.toolbar(tester).onSelectDisplay(kViewerDisplayAuto);
    await tester.pump();
    fixture.calls.clear();
    reply.complete(false);
    await tester.pump();
    await tester.runAsync(
      () => Future<void>.delayed(const Duration(milliseconds: 100)),
    );
    await tester.pump();
    expect(fixture.toolbar(tester).activeDisplay, kViewerDisplayAuto);
    expect(fixture.sent('stop'), isEmpty);
    expect(fixture.starts, 1);
  });

  testWidgets(
    'a late successful follow does not clear a newer manual selection',
    (tester) async {
      final fixture = _DisplayFixture();
      await fixture.open(tester);
      final reply = fixture.delay('setDisplayFollow');
      fixture.toolbar(tester).onToggleFollowCursor();
      await tester.pump();
      fixture.toolbar(tester).onSelectDisplay(1);
      await tester.pump();
      reply.complete(true);
      await tester.pump();
      expect(fixture.sent('switchDisplay'), isEmpty);
      fixture
        ..followRequestId =
            (fixture.sent('setDisplayFollow').last.arguments
                    as Map)['requestId']
                as int
        ..follow = 0
        ..followResults = 1;
      await fixture.poll(tester);
      expect(fixture.toolbar(tester).activeDisplay, 1);
    },
  );

  for (final kind in ['switch', 'window', 'follow']) {
    testWidgets('a busy subscription keeps layout intent after $kind', (
      tester,
    ) async {
      final fixture = _DisplayFixture();
      await fixture.open(tester);
      final reply = fixture.delay('captureDisplays');
      fixture.toolbar(tester).onIndependentDisplays!();
      await tester.pump();
      fixture.command(fixture.toolbar(tester), kind);
      await tester.pump();
      expect(fixture.sent('captureDisplays'), hasLength(1));
      reply.complete(true);
      await tester.pump();
      // Completing teardown and reconnecting replays the accepted two-screen
      // preference, rather than losing it to the rejected overlapping action.
      await fixture.change(tester, 'reconnect');
      expect(fixture.sent('captureDisplays'), hasLength(2));
      expect((fixture.sent('captureDisplays').last.arguments as Map)['set'], [
        0,
        1,
      ]);
    });
  }

  for (final kind in ['follow', 'mode', 'virtual']) {
    testWidgets('current authorized $kind command is still sent', (
      tester,
    ) async {
      final fixture = _DisplayFixture();
      await fixture.open(tester);
      fixture.command(fixture.toolbar(tester), kind);
      await tester.pump();
      final method = {
        'follow': 'setDisplayFollow',
        'mode': 'setDisplayMode',
        'virtual': 'controlDisplays',
      }[kind]!;
      expect(fixture.sent(method), hasLength(1));
      expect(find.byType(SnackBar), findsNothing);
    });
  }

  testWidgets('restore remains available when input permission is withdrawn', (
    tester,
  ) async {
    final fixture = _DisplayFixture()..input = false;
    await fixture.open(tester);
    fixture.toolbar(tester).onControlDisplays!(2, 0);
    await tester.pump();
    expect(
      (fixture.sent('controlDisplays').single.arguments as Map)['action'],
      2,
    );
  });

  for (final kind in ['switch', 'independent', 'window', 'query']) {
    testWidgets('view-only session still permits $kind', (tester) async {
      final fixture = _DisplayFixture()..input = false;
      await fixture.open(tester);
      fixture.command(fixture.toolbar(tester), kind);
      await tester.pump();
      final method = {
        'switch': 'switchDisplay',
        'independent': 'captureDisplays',
        'window': 'openDisplayWindow',
        'query': 'controlDisplays',
      }[kind]!;
      expect(fixture.sent(method), hasLength(1));
      expect(find.byType(SnackBar), findsNothing);
    });
  }

  for (final kind in ['follow', 'mode', 'virtual']) {
    testWidgets('$kind rechecks revoked input', (tester) async {
      final fixture = _DisplayFixture();
      await fixture.open(tester);
      final old = fixture.toolbar(tester);
      fixture.input = false;
      await fixture.poll(tester);
      fixture.calls.clear();
      fixture.command(old, kind);
      await tester.pump();
      expect(
        fixture.calls.where((call) => _commands.contains(call.method)),
        isEmpty,
      );
    });
  }

  testWidgets('resolution callback stays bound to its output', (tester) async {
    final fixture = _DisplayFixture();
    await fixture.open(tester);
    final old = fixture.toolbar(tester);
    fixture.output = 1;
    await fixture.poll(tester);
    old.onSelectMode(_mode);
    await tester.pump();
    expect(fixture.sent('setDisplayMode'), isEmpty);
    fixture.toolbar(tester).onSelectMode(_mode);
    await tester.pump();
    expect(
      (fixture.sent('setDisplayMode').single.arguments as Map)['display'],
      1,
    );
  });

  testWidgets(
    'open resolution menu cannot retarget after the streamed output changes',
    (tester) async {
      final fixture = _DisplayFixture();
      await fixture.open(tester);
      await tester.tap(find.byTooltip('修改分辨率（会话内生效，断开后恢复）'));
      await tester.pumpAndSettle();
      fixture.output = 1;
      await fixture.poll(tester);
      await tester.tap(find.text(_mode.label));
      await tester.pumpAndSettle();
      expect(fixture.sent('setDisplayMode'), isEmpty);
    },
  );

  testWidgets('resolution choice must still be in the announced list', (
    tester,
  ) async {
    final fixture = _DisplayFixture();
    await fixture.open(tester);
    final old = fixture.toolbar(tester);
    fixture.modeAvailable = false;
    await fixture.poll(tester);
    old.onSelectMode(_mode);
    await tester.pump();
    expect(fixture.sent('setDisplayMode'), isEmpty);
  });

  testWidgets(
    'a new connection immediately requests its own missing mode list',
    (tester) async {
      final fixture = _DisplayFixture()..modeLists = 0;
      await fixture.open(tester);
      expect(fixture.sent('requestDisplayModes'), hasLength(1));
      fixture.calls.clear();
      await fixture.change(tester, 'replacement');
      expect(fixture.sent('requestDisplayModes'), hasLength(1));
    },
  );

  testWidgets(
    'old window completion cannot keep or clear the new opening lock',
    (tester) async {
      final fixture = _DisplayFixture();
      await fixture.open(tester);
      final old = fixture.delay('openDisplayWindow');
      fixture.toolbar(tester).onOpenDisplayWindow!(1);
      await tester.pump();
      expect(fixture.sent('openDisplayWindow'), hasLength(1));
      await fixture.change(tester, 'replacement');
      fixture.calls.clear();
      final next = fixture.delay('openDisplayWindow');
      fixture.toolbar(tester).onOpenDisplayWindow!(1);
      await tester.pump();
      expect(fixture.sent('openDisplayWindow'), hasLength(1));
      old.complete(false);
      await tester.pump();
      fixture.toolbar(tester).onOpenDisplayWindow!(1);
      await tester.pump();
      expect(fixture.sent('openDisplayWindow'), hasLength(1));
      next.complete(true);
      await tester.pump();
      expect(find.byType(SnackBar), findsNothing);
    },
  );
}
