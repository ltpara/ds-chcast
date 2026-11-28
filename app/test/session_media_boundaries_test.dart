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

class _MediaFixture {
  final target = ValueNotifier(_first);
  final calls = <MethodCall>[];
  final pending = <String, Completer<Object?>>{};
  final replies = <Completer<Object?>>[];
  int starts = 0;
  String state = 'streaming';
  bool available = true;
  bool playbackFailed = false;
  bool systemAudio = true;
  bool voiceActive = false;
  bool noiseSuppression = true;

  RemoteToolbar toolbar(WidgetTester tester) =>
      tester.widget<RemoteToolbar>(find.byType(RemoteToolbar));

  Future<void> open(WidgetTester tester) async {
    final directory = Directory.systemTemp.createTempSync('chast-media-owner-');
    final pin = 'A' * 64;
    final trust = File('${directory.path}/trust.json')
      ..writeAsStringSync(
        jsonEncode({_first.trustKey: pin, _second.trustKey: pin}),
      );
    StreamPreferences.configPathOverride = '${directory.path}/ui.json';
    ViewPreferences.configPathOverride = '${directory.path}/ui.json';
    final messenger = tester.binding.defaultBinaryMessenger;
    const native = MethodChannel('chast/viewer');
    const gpu = MethodChannel('flutter_gpu_texture_renderer');
    Completer<void>? disposedTexture;
    messenger.setMockMethodCallHandler(gpu, (call) async {
      if (call.method == 'unregisterTexture' &&
          disposedTexture != null &&
          !disposedTexture!.isCompleted) {
        disposedTexture!.complete();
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
          return null;
        case 'status':
          return {
            'state': state,
            'width': 640,
            'height': 480,
            'sourceWidth': 640,
            'sourceHeight': 480,
            'published': 1,
            'inputEnabled': true,
            'audioAnnounced': available && systemAudio,
            'audioEnabled': available && systemAudio && !playbackFailed,
            'audioError': playbackFailed ? 'playback: device unavailable' : '',
            'voiceEnabled': voiceActive,
            'voicePlaybackEnabled': voiceActive && !playbackFailed,
            'voiceDevice': '',
            'permissions': available ? ViewerPermission.microphone : 0,
            'audioAec': true,
            'audioNoiseSuppression': noiseSuppression,
            'serverFingerprint': pin,
          };
        case 'listAudioOutputs':
          return [
            {'id': 'speaker-test', 'name': 'Test speaker'},
          ];
        case 'listMicrophones':
          return [
            {'id': 'mic-test', 'name': 'Test microphone'},
          ];
        case 'loadPassword':
          return '';
        case 'takeCompletedFiles':
          return <Object>[];
        case 'refreshRemoteCursor':
          return false;
        case 'setAudioMuted':
        case 'setMicrophone':
        case 'setVoiceCall':
        case 'selectAudioOutput':
        case 'selectMicrophone':
        case 'setAudioProcessing':
        case 'setKeyCapture':
          return true;
        default:
          return null;
      }
    });
    addTearDown(() async {
      disposedTexture = Completer<void>();
      await tester.pumpWidget(const SizedBox.shrink());
      for (final reply in replies) {
        if (!reply.isCompleted) reply.complete(null);
      }
      await tester.pump();
      await tester.runAsync(
        () => disposedTexture!.future.timeout(const Duration(seconds: 3)),
      );
      await tester.pump();
      messenger.setMockMethodCallHandler(native, null);
      messenger.setMockMethodCallHandler(gpu, null);
      StreamPreferences.configPathOverride = null;
      ViewPreferences.configPathOverride = null;
      target.dispose();
      directory.deleteSync(recursive: true);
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

  Future<void> replace(WidgetTester tester) async {
    target.value = _second;
    await tester.pump();
    await waitForStart(tester, 2);
  }

  Future<void> reconnect(WidgetTester tester) async {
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
    await tester.pump();
    await waitForStart(tester, 2);
  }

  Completer<Object?> delay(String method) {
    final reply = Completer<Object?>();
    replies.add(reply);
    pending[method] = reply;
    return reply;
  }

  Future<void> menu(WidgetTester tester, String kind) async {
    await tester.longPress(
      find.byTooltip(kind == 'output' ? '静音（长按选择输出设备）' : '开启麦克风（长按选择设备）'),
    );
    await tester.pumpAndSettle();
  }

  void command(RemoteToolbar bar, String method) {
    switch (method) {
      case 'setAudioMuted':
        bar.onToggleAudio();
      case 'setMicrophone':
        bar.onToggleMicrophone();
      case 'setVoiceCall':
        bar.onToggleVoiceCall();
      case 'selectAudioOutput':
        unawaited(bar.onSelectAudioOutput('speaker-test'));
      case 'selectMicrophone':
        unawaited(bar.onSelectMicrophone('mic-test'));
      case 'setAudioProcessing':
        unawaited(bar.onSetAudioProcessing(false, true));
      default:
        throw StateError(method);
    }
  }
}

void main() {
  testWidgets(
    'failed voice output can retry the current device and end the call',
    (tester) async {
      final fixture = _MediaFixture()
        ..systemAudio = false
        ..voiceActive = true
        ..playbackFailed = true;
      await fixture.open(tester);
      final button = find.byTooltip('语音输出不可用（点击结束，长按选择设备）');
      await tester.longPress(button);
      await tester.pumpAndSettle();
      await tester.tap(find.text('系统默认输出'));
      await tester.pumpAndSettle();
      expect(
        fixture.calls
            .where((call) => call.method == 'selectAudioOutput')
            .map((call) => call.arguments),
        [''],
      );
      await tester.tap(button);
      await tester.pumpAndSettle();
      expect(
        fixture.calls
            .where((call) => call.method == 'setVoiceCall')
            .map((call) => call.arguments),
        [false],
      );
    },
  );
  for (final active in [false, true]) {
    testWidgets('voice-only output menu works active=$active', (tester) async {
      final fixture = _MediaFixture()
        ..systemAudio = false
        ..voiceActive = active;
      await fixture.open(tester);
      await tester.longPress(
        find.byIcon(
          active ? Icons.phone_in_talk_rounded : Icons.phone_outlined,
        ),
      );
      await tester.pumpAndSettle();
      expect(find.text('Test speaker'), findsOneWidget);
      await tester.tap(find.text('Test speaker'));
      await tester.pumpAndSettle();
      expect(
        fixture.calls
            .where((call) => call.method == 'selectAudioOutput')
            .map((call) => call.arguments),
        ['speaker-test'],
      );
      expect(
        fixture.calls.where((call) => call.method == 'setVoiceCall'),
        isEmpty,
      );
    });
  }
  testWidgets(
    'voice output menu rejects a choice after microphone permission is revoked',
    (tester) async {
      final fixture = _MediaFixture()..voiceActive = true;
      await fixture.open(tester);
      await tester.longPress(find.byIcon(Icons.phone_in_talk_rounded));
      await tester.pumpAndSettle();
      expect(find.text('Test speaker'), findsOneWidget);
      fixture.available = false;
      await fixture.poll(tester);
      await tester.tap(find.text('Test speaker'));
      await tester.pumpAndSettle();
      expect(
        fixture.calls.where((call) => call.method == 'selectAudioOutput'),
        isEmpty,
      );
    },
  );
  for (final sameOutput in [false, true]) {
    testWidgets('output failure permits recovery selection same=$sameOutput', (
      tester,
    ) async {
      final fixture = _MediaFixture()..playbackFailed = true;
      await fixture.open(tester);
      await fixture.menu(tester, 'output');
      await tester.tap(find.text(sameOutput ? '系统默认输出' : 'Test speaker'));
      await tester.pumpAndSettle();
      expect(
        fixture.calls
            .where((call) => call.method == 'selectAudioOutput')
            .map((call) => call.arguments),
        [sameOutput ? '' : 'speaker-test'],
      );
    });
  }
  for (final setting in ['aec', 'noiseSuppression']) {
    testWidgets(
      'processing menu sends only selected setting $setting despite stale status',
      (tester) async {
        final fixture = _MediaFixture();
        await fixture.open(tester);
        await fixture.menu(tester, 'aec');
        // A native update from another window need not have reached this poll.
        await tester.tap(find.text(setting == 'aec' ? '回声消除' : '噪声抑制'));
        await tester.pumpAndSettle();
        expect(
          fixture.calls
              .lastWhere((call) => call.method == 'setAudioProcessing')
              .arguments,
          {setting: false},
        );
      },
    );
  }

  testWidgets('media callbacks remain inert while the old connection stops', (
    tester,
  ) async {
    final fixture = _MediaFixture();
    await fixture.open(tester);
    final old = fixture.toolbar(tester);
    final stopped = fixture.delay('stop');
    fixture.target.value = _second;
    await tester.pump();
    final methods = [
      'setAudioMuted',
      'setMicrophone',
      'setVoiceCall',
      'selectAudioOutput',
      'selectMicrophone',
      'setAudioProcessing',
    ];
    final before = fixture.calls
        .where((call) => methods.contains(call.method))
        .length;
    for (final method in methods) {
      fixture.command(old, method);
      fixture.command(fixture.toolbar(tester), method);
    }
    await tester.pump();
    expect(
      fixture.calls.where((call) => methods.contains(call.method)).length,
      before,
    );
    stopped.complete(null);
    await fixture.waitForStart(tester, 2);
    fixture.command(fixture.toolbar(tester), 'setMicrophone');
    await tester.pump();
    expect(
      fixture.calls.where((call) => call.method == 'setMicrophone').length,
      1,
    );
  });

  for (final method in ['listAudioOutputs', 'listMicrophones']) {
    testWidgets('$method drops successful enumeration after replacement', (
      tester,
    ) async {
      final fixture = _MediaFixture();
      await fixture.open(tester);
      final reply = fixture.delay(method);
      final result = method == 'listAudioOutputs'
          ? fixture.toolbar(tester).onLoadAudioOutputs()
          : fixture.toolbar(tester).onLoadMicrophones();
      await fixture.replace(tester);
      reply.complete([
        {'id': 'old-device', 'name': 'Old device'},
      ]);
      expect(await result, isEmpty);
    });
  }

  testWidgets('microphone rejection is reported only to the current session', (
    tester,
  ) async {
    final fixture = _MediaFixture();
    await fixture.open(tester);
    final reply = fixture.delay('setMicrophone');
    fixture.command(fixture.toolbar(tester), 'setMicrophone');
    await tester.pump();
    await fixture.reconnect(tester);
    reply.complete(false);
    await tester.pumpAndSettle();
    expect(find.text('主机未授权麦克风，无法开启'), findsNothing);
    final currentReply = fixture.delay('setMicrophone');
    fixture.command(fixture.toolbar(tester), 'setMicrophone');
    await tester.pump();
    currentReply.complete(false);
    await tester.pumpAndSettle();
    expect(find.text('主机未授权麦克风，无法开启'), findsOneWidget);
  });

  for (final kind in ['output', 'microphone', 'aec']) {
    final method = kind == 'output'
        ? 'selectAudioOutput'
        : kind == 'microphone'
        ? 'selectMicrophone'
        : 'setAudioProcessing';
    final label = kind == 'output'
        ? 'Test speaker'
        : kind == 'microphone'
        ? 'Test microphone'
        : '回声消除';
    for (final boundary in ['none', 'replacement', 'revocation']) {
      testWidgets('$kind menu selection respects $boundary', (tester) async {
        final fixture = _MediaFixture();
        await fixture.open(tester);
        await fixture.menu(tester, kind);
        if (boundary == 'replacement') await fixture.replace(tester);
        if (boundary == 'revocation') {
          fixture.available = false;
          await fixture.poll(tester);
        }
        await tester.tap(find.text(label));
        await tester.pumpAndSettle();
        expect(
          fixture.calls.where((call) => call.method == method).length,
          boundary == 'none' ? 1 : 0,
        );
      });
    }
  }

  for (final method in [
    'selectAudioOutput',
    'selectMicrophone',
    'setAudioProcessing',
    'setMicrophone',
    'setVoiceCall',
  ]) {
    for (final replaced in [false, true]) {
      testWidgets(
        '$method failure belongs to its connection, replaced=$replaced',
        (tester) async {
          final fixture = _MediaFixture();
          await fixture.open(tester);
          final reply = fixture.delay(method);
          fixture.command(fixture.toolbar(tester), method);
          await tester.pump();
          expect(
            fixture.calls.where((call) => call.method == method).length,
            1,
          );
          if (replaced) await fixture.replace(tester);
          reply.completeError(
            PlatformException(code: 'test', message: 'media failure'),
          );
          await tester.pumpAndSettle();
          expect(
            find.text('media failure'),
            replaced ? findsNothing : findsOneWidget,
          );
        },
      );
    }
  }

  for (final method in ['listAudioOutputs', 'listMicrophones']) {
    for (final replaced in [false, true]) {
      testWidgets(
        '$method late enumeration belongs to its connection, replaced=$replaced',
        (tester) async {
          final fixture = _MediaFixture();
          await fixture.open(tester);
          final reply = fixture.delay(method);
          final result = method == 'listAudioOutputs'
              ? fixture.toolbar(tester).onLoadAudioOutputs()
              : fixture.toolbar(tester).onLoadMicrophones();
          await tester.pump();
          if (replaced) await fixture.replace(tester);
          reply.completeError(
            PlatformException(code: 'test', message: 'device list failure'),
          );
          await result;
          await tester.pumpAndSettle();
          expect(
            find.text('device list failure'),
            replaced ? findsNothing : findsOneWidget,
          );
        },
      );
    }
  }

  for (final method in [
    'setAudioMuted',
    'setMicrophone',
    'setVoiceCall',
    'selectAudioOutput',
    'selectMicrophone',
    'setAudioProcessing',
  ]) {
    testWidgets('$method callback cannot act after reconnect', (tester) async {
      final fixture = _MediaFixture();
      await fixture.open(tester);
      final old = fixture.toolbar(tester);
      await fixture.reconnect(tester);
      final before = fixture.calls
          .where((call) => call.method == method)
          .length;
      fixture.command(old, method);
      await tester.pumpAndSettle();
      expect(
        fixture.calls.where((call) => call.method == method).length,
        before,
      );
      fixture.command(fixture.toolbar(tester), method);
      await tester.pumpAndSettle();
      expect(
        fixture.calls.where((call) => call.method == method).length,
        before + 1,
      );
    });
  }

  testWidgets('AEC menu preserves noise suppression changed in another view', (
    tester,
  ) async {
    final fixture = _MediaFixture();
    await fixture.open(tester);
    await fixture.menu(tester, 'aec');
    fixture.noiseSuppression = false;
    await fixture.poll(tester);
    await tester.tap(find.text('回声消除'));
    await tester.pumpAndSettle();
    expect(
      fixture.calls
          .lastWhere((call) => call.method == 'setAudioProcessing')
          .arguments,
      {'aec': false},
    );
  });
}
