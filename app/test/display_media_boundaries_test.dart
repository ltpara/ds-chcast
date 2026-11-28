import 'dart:async';
import 'dart:io';

import 'package:chast_viewer/pages/display_window_page.dart';
import 'package:chast_viewer/view_prefs.dart';
import 'package:chast_viewer/viewer_bridge.dart';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

class _DisplayMediaFixture {
  bool available = true;
  Map<String, Object> recovery = {};
  bool playbackFailed = false;
  bool systemAudio = true;
  bool voiceActive = false;
  bool aec = true;
  bool noise = true;
  final calls = <MethodCall>[];
  Completer<Object?>? enumeration;

  Future<void> open(WidgetTester tester) async {
    final directory = Directory.systemTemp.createTempSync(
      'chast-display-media-',
    );
    ViewPreferences.configPathOverride = '${directory.path}/ui.json';
    tester.view.physicalSize = const Size(1200, 800);
    tester.view.devicePixelRatio = 1;
    final messenger = tester.binding.defaultBinaryMessenger;
    const native = MethodChannel('chast/viewer');
    const gpu = MethodChannel('flutter_gpu_texture_renderer');
    messenger.setMockMethodCallHandler(gpu, (call) async => 1);
    messenger.setMockMethodCallHandler(native, (call) async {
      calls.add(call);
      switch (call.method) {
        case 'status':
          return {
            'state': 'streaming',
            'inputEnabled': true,
            ...recovery,
            'permissions': available ? ViewerPermission.microphone : 0,
            'audioAnnounced': available && systemAudio,
            'audioEnabled': available && systemAudio && !playbackFailed,
            'audioError': playbackFailed ? 'playback: device unavailable' : '',
            'voiceEnabled': voiceActive,
            'voicePlaybackEnabled': voiceActive && !playbackFailed,
            'voiceDevice': '',
            'audioAec': aec,
            'audioNoiseSuppression': noise,
          };
        case 'displayStreams':
          return {
            'active': true,
            'focused': 7,
            'streams': [
              {
                'streamId': 7,
                'displayIndex': 0,
                'width': 640,
                'height': 480,
                'sourceWidth': 640,
                'sourceHeight': 480,
                'published': 1,
                'originX': 0,
                'originY': 0,
                'ready': true,
                'bound': true,
              },
            ],
          };
        case 'listAudioOutputs':
        case 'listMicrophones':
          return enumeration != null
              ? await enumeration!.future
              : [
                  {'id': 'device-test', 'name': 'Test device'},
                ];
        case 'takeDisplayCursors':
          return [];
        case 'bindDisplayOutput':
        case 'selectAudioOutput':
        case 'selectMicrophone':
        case 'setAudioProcessing':
          return true;
        default:
          return null;
      }
    });
    addTearDown(() async {
      if (enumeration != null && !enumeration!.isCompleted) {
        enumeration!.complete([]);
      }
      await tester.pumpWidget(const SizedBox.shrink());
      await tester.pumpAndSettle();
      messenger.setMockMethodCallHandler(native, null);
      messenger.setMockMethodCallHandler(gpu, null);
      ViewPreferences.configPathOverride = null;
      tester.view.resetPhysicalSize();
      tester.view.resetDevicePixelRatio();
      directory.deleteSync(recursive: true);
    });
    await tester.pumpWidget(
      const MaterialApp(home: DisplayWindowPage(streamId: 7)),
    );
    await tester.pump();
    await poll(tester);
  }

  Future<void> poll(WidgetTester tester) async {
    await tester.pump(const Duration(milliseconds: 250));
    await tester.pump();
  }

  Future<void> menu(WidgetTester tester, String kind) async {
    final target = find.descendant(
      of: find.byTooltip(kind == 'output' ? '静音（长按选择输出设备）' : '开启麦克风（长按选择设备）'),
      matching: find.byType(InkWell),
    );
    expect(
      tester.widget<InkWell>(target).onLongPress,
      isNotNull,
      reason: calls.map((call) => call.method).join(','),
    );
    await tester.longPress(target);
    await tester.pumpAndSettle();
    expect(
      calls
          .where(
            (call) =>
                call.method ==
                (kind == 'output' ? 'listAudioOutputs' : 'listMicrophones'),
          )
          .length,
      1,
    );
  }
}

void main() {
  testWidgets(
    'independent display mirrors host-wide recovery without controlling the host',
    (tester) async {
      final fixture = _DisplayMediaFixture();
      await fixture.open(tester);
      fixture.recovery = {
        'displayRecoveryReceived': true,
        'displayRecoveryPending': 1,
        'displayOccupancyKnown': true,
        'displayRecoveryError': 'driver refused restore',
      };
      await fixture.poll(tester);
      expect(find.text('主机仍有 1 项显示恢复未完成'), findsOneWidget);
      fixture.recovery = {
        'displayRecoveryReceived': true,
        'displayModesBusy': true,
        'displayOccupancyKnown': true,
      };
      await fixture.poll(tester);
      expect(find.text('主机临时分辨率正在使用或恢复'), findsOneWidget);
      fixture.recovery = {
        'displayRecoveryReceived': true,
        'displayTopologyPending': 1,
        'displayOccupancyKnown': true,
        'displayTopologyError': 'topology driver refused restore',
      };
      await fixture.poll(tester);
      expect(find.text('显示布局：topology driver refused restore'), findsOneWidget);
      fixture.recovery = {
        'displayRecoveryReceived': true,
        'displayTopologyRestored': 1,
        'displayOccupancyKnown': true,
      };
      await fixture.poll(tester);
      expect(find.text('主机已完成 1 项显示布局恢复'), findsOneWidget);
      expect(
        fixture.calls.where(
          (call) =>
              call.method == 'setDisplayMode' ||
              call.method == 'controlDisplays',
        ),
        isEmpty,
      );
    },
  );
  for (final failed in [false, true]) {
    testWidgets('display voice-only output menu retries failed=$failed', (
      tester,
    ) async {
      final fixture = _DisplayMediaFixture()
        ..systemAudio = false
        ..voiceActive = true
        ..playbackFailed = failed;
      await fixture.open(tester);
      await tester.longPress(
        find.byIcon(
          failed ? Icons.phone_disabled_rounded : Icons.phone_in_talk_rounded,
        ),
      );
      await tester.pumpAndSettle();
      expect(find.text('Test device'), findsOneWidget);
      await tester.tap(find.text(failed ? '系统默认输出' : 'Test device'));
      await tester.pumpAndSettle();
      expect(
        fixture.calls
            .where((call) => call.method == 'selectAudioOutput')
            .map((call) => call.arguments),
        [failed ? '' : 'device-test'],
      );
      expect(
        fixture.calls.where((call) => call.method == 'setVoiceCall'),
        isEmpty,
      );
    });
  }
  for (final sameOutput in [false, true]) {
    testWidgets(
      'display output failure permits recovery selection same=$sameOutput',
      (tester) async {
        final fixture = _DisplayMediaFixture()..playbackFailed = true;
        await fixture.open(tester);
        await fixture.menu(tester, 'output');
        await tester.tap(find.text(sameOutput ? '系统默认输出' : 'Test device'));
        await tester.pumpAndSettle();
        expect(
          fixture.calls
              .where((call) => call.method == 'selectAudioOutput')
              .map((call) => call.arguments),
          [sameOutput ? '' : 'device-test'],
        );
      },
    );
  }
  for (final setting in ['aec', 'noiseSuppression']) {
    testWidgets(
      'display processing sends only selected setting $setting despite stale status',
      (tester) async {
        final fixture = _DisplayMediaFixture();
        await fixture.open(tester);
        await fixture.menu(tester, 'aec');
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

  for (final kind in ['output', 'microphone', 'aec']) {
    final method = kind == 'output'
        ? 'selectAudioOutput'
        : kind == 'microphone'
        ? 'selectMicrophone'
        : 'setAudioProcessing';
    for (final revoked in [false, true]) {
      testWidgets('display $kind selection respects revocation=$revoked', (
        tester,
      ) async {
        final fixture = _DisplayMediaFixture();
        await fixture.open(tester);
        await fixture.menu(tester, kind);
        fixture.available = !revoked;
        await fixture.poll(tester);
        await tester.tap(find.text(kind == 'aec' ? '回声消除' : 'Test device'));
        await tester.pumpAndSettle();
        expect(
          fixture.calls.where((call) => call.method == method).length,
          revoked ? 0 : 1,
        );
      });
    }
  }

  for (final kind in ['output', 'microphone']) {
    testWidgets(
      'display $kind enumeration cannot open a menu after revocation',
      (tester) async {
        final fixture = _DisplayMediaFixture();
        await fixture.open(tester);
        fixture.enumeration = Completer<Object?>();
        await fixture.menu(tester, kind);
        fixture.available = false;
        await fixture.poll(tester);
        fixture.enumeration!.complete([
          {'id': 'device-test', 'name': 'Test device'},
        ]);
        await tester.pumpAndSettle();
        expect(find.text('Test device'), findsNothing);
      },
    );
  }

  testWidgets(
    'display AEC menu applies chosen value and preserves other switch',
    (tester) async {
      final fixture = _DisplayMediaFixture();
      await fixture.open(tester);
      await fixture.menu(tester, 'aec');
      // Another display has already disabled both while this menu was open.
      fixture.aec = false;
      fixture.noise = false;
      await fixture.poll(tester);
      await tester.tap(find.text('回声消除'));
      await tester.pumpAndSettle();
      expect(
        fixture.calls
            .lastWhere((call) => call.method == 'setAudioProcessing')
            .arguments,
        {'aec': false},
      );
    },
  );
}
