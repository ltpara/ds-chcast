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

class _KeyboardFixture {
  final target = ValueNotifier(_first);
  final requests = <String>[];
  final captures = <bool>[];
  final pending = <String, Completer<void>>{};
  final replies = <Completer<void>>[];
  int starts = 0;
  int stops = 0;
  Completer<void>? pendingStop;
  String state = 'streaming';

  RemoteToolbar toolbar(WidgetTester tester) =>
      tester.widget<RemoteToolbar>(find.byType(RemoteToolbar));

  Future<void> open(WidgetTester tester) async {
    final directory = Directory.systemTemp.createTempSync(
      'chast-keyboard-mode-',
    );
    final pin = 'A' * 64;
    final trust = File('${directory.path}/trust.json')
      ..writeAsStringSync(
        jsonEncode({_first.trustKey: pin, _second.trustKey: pin}),
      );
    StreamPreferences.configPathOverride = '${directory.path}/ui.json';
    ViewPreferences.configPathOverride = '${directory.path}/ui.json';
    ViewPreferences.update(
      peerId: _first.preferencesKey,
      keyboardMode: 'physical',
    );
    ViewPreferences.update(
      peerId: _second.preferencesKey,
      keyboardMode: 'legacy',
    );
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
      switch (call.method) {
        case 'stop':
          ++stops;
          await pendingStop?.future;
          return null;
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
            'serverFingerprint': pin,
          };
        case 'loadPassword':
          return '';
        case 'takeCompletedFiles':
          return <Object>[];
        case 'refreshRemoteCursor':
          return false;
        case 'setKeyboardMode':
          final mode = call.arguments as String;
          requests.add(mode);
          await pending.remove(mode)?.future;
          return null;
        case 'setKeyCapture':
          captures.add(call.arguments as bool);
          return true;
        default:
          return null;
      }
    });
    addTearDown(() async {
      disposedTexture = Completer<void>();
      await tester.pumpWidget(const SizedBox.shrink());
      for (final reply in replies) {
        if (!reply.isCompleted) reply.complete();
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
    await tester.pump(const Duration(milliseconds: 300));
    await tester.pump();
  }

  Future<Completer<void>> change(
    WidgetTester tester,
    ViewerKeyboardMode mode,
  ) async {
    final reply = Completer<void>();
    replies.add(reply);
    pending[mode.name] = reply;
    final before = requests.length;
    toolbar(tester).onKeyboardMode!(mode);
    await tester.pump();
    expect(requests.skip(before), contains(mode.name));
    return reply;
  }

  Future<void> replace(WidgetTester tester, ConnectTarget next) async {
    final expected = starts + 1;
    target.value = next;
    await tester.pump();
    await waitForStart(tester, expected);
  }

  Future<void> reconnect(WidgetTester tester) async {
    final expected = starts + 1;
    await beginReconnect(tester);
    await waitForStart(tester, expected);
  }

  Future<void> beginReconnect(WidgetTester tester) async {
    state = 'ended';
    await tester.pump(const Duration(milliseconds: 300));
    await tester.pump();
    final button = tester.widget<FilledButton>(
      find.ancestor(of: find.text('重新连接'), matching: find.byType(FilledButton)),
    );
    button.onPressed!();
    await tester.pump();
  }
}

void main() {
  for (final failure in [false, true]) {
    testWidgets(
      'current keyboard reply preserves success/error behavior $failure',
      (tester) async {
        final fixture = _KeyboardFixture();
        await fixture.open(tester);
        final reply = await fixture.change(tester, ViewerKeyboardMode.local);
        if (failure) {
          reply.completeError(
            PlatformException(code: 'test', message: 'mode failed'),
          );
        } else {
          reply.complete();
        }
        await tester.pumpAndSettle();
        expect(
          ViewPreferences.load(peerId: _first.preferencesKey).keyboardMode,
          failure ? 'physical' : 'local',
        );
        expect(
          fixture.toolbar(tester).keyboardMode,
          failure ? ViewerKeyboardMode.physical : ViewerKeyboardMode.local,
        );
        expect(
          find.text('mode failed'),
          failure ? findsOneWidget : findsNothing,
        );
      },
    );

    for (final boundary in ['replacement', 'return to original', 'reconnect']) {
      testWidgets(
        'late keyboard reply after $boundary has no effect, failure=$failure',
        (tester) async {
          final fixture = _KeyboardFixture();
          await fixture.open(tester);
          final reply = await fixture.change(tester, ViewerKeyboardMode.local);
          if (boundary == 'reconnect') {
            await fixture.reconnect(tester);
          } else {
            await fixture.replace(tester, _second);
            if (boundary == 'return to original') {
              await fixture.replace(tester, _first);
            }
          }
          final capturesBefore = fixture.captures.length;
          if (failure) {
            reply.completeError(
              PlatformException(code: 'test', message: 'old mode failed'),
            );
          } else {
            reply.complete();
          }
          await tester.pumpAndSettle();
          expect(
            ViewPreferences.load(peerId: _first.preferencesKey).keyboardMode,
            'physical',
          );
          expect(
            ViewPreferences.load(peerId: _second.preferencesKey).keyboardMode,
            'legacy',
          );
          expect(
            fixture.toolbar(tester).keyboardMode,
            boundary == 'replacement'
                ? ViewerKeyboardMode.legacy
                : ViewerKeyboardMode.physical,
          );
          expect(find.text('old mode failed'), findsNothing);
          expect(
            fixture.captures.length,
            capturesBefore,
            reason: 'A stale result must not request focus or native capture.',
          );
        },
      );
    }
  }

  testWidgets('new target restores its own keyboard preference', (
    tester,
  ) async {
    final fixture = _KeyboardFixture();
    await fixture.open(tester);
    await fixture.replace(tester, _second);
    expect(fixture.toolbar(tester).keyboardMode, ViewerKeyboardMode.legacy);
  });

  testWidgets(
    'old reply cannot unblock an in-flight change on the new target',
    (tester) async {
      final fixture = _KeyboardFixture();
      await fixture.open(tester);
      final oldReply = await fixture.change(tester, ViewerKeyboardMode.local);
      await fixture.replace(tester, _second);
      fixture.toolbar(tester).onToggleControl();
      await tester.pumpAndSettle();
      final newReply = await fixture.change(
        tester,
        ViewerKeyboardMode.physical,
      );
      oldReply.complete();
      await tester.pump(const Duration(milliseconds: 300));
      await tester.pump();
      expect(fixture.toolbar(tester).specialKeysAvailable, isFalse);
      expect(fixture.toolbar(tester).keyboardMode, ViewerKeyboardMode.legacy);
      newReply.complete();
      await tester.pumpAndSettle();
      expect(fixture.toolbar(tester).specialKeysAvailable, isTrue);
      expect(fixture.toolbar(tester).keyboardMode, ViewerKeyboardMode.physical);
      expect(
        ViewPreferences.load(peerId: _first.preferencesKey).keyboardMode,
        'physical',
      );
      expect(
        ViewPreferences.load(peerId: _second.preferencesKey).keyboardMode,
        'physical',
      );
    },
  );

  for (final boundary in ['replacement', 'reconnect']) {
    testWidgets('pending capture cannot enable during slow $boundary', (
      tester,
    ) async {
      final fixture = _KeyboardFixture();
      await fixture.open(tester);
      final modeReply = Completer<void>();
      fixture.replies.add(modeReply);
      fixture.pending['physical'] = modeReply;
      final modeRequestsBefore = fixture.requests.length;
      fixture.toolbar(tester).onToggleControl();
      await tester.pump();
      expect(fixture.requests.skip(modeRequestsBefore), contains('physical'));
      final stopReply = Completer<void>();
      fixture.replies.add(stopReply);
      fixture.pendingStop = stopReply;
      if (boundary == 'replacement') {
        fixture.target.value = _second;
        await tester.pump();
      } else {
        await fixture.beginReconnect(tester);
      }
      for (var i = 0; i < 100 && fixture.stops == 0; ++i) {
        await tester.runAsync(
          () => Future<void>.delayed(const Duration(milliseconds: 10)),
        );
        await tester.pump();
      }
      expect(fixture.stops, 1);
      expect(fixture.starts, 1);
      final captureCount = fixture.captures.length;
      modeReply.complete();
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 300));
      expect(
        fixture.captures.skip(captureCount),
        isNot(contains(true)),
        reason: 'A delayed mode reply must not enable capture during teardown.',
      );
      if (find.byType(RemoteToolbar).evaluate().isNotEmpty) {
        expect(fixture.toolbar(tester).specialKeysAvailable, isFalse);
      }
      stopReply.complete();
      await fixture.waitForStart(tester, 2);
      fixture.toolbar(tester).onToggleControl();
      await tester.pumpAndSettle();
      expect(fixture.toolbar(tester).specialKeysAvailable, isTrue);
      expect(fixture.captures.last, isTrue);
    });
  }

  for (final failure in [false, true]) {
    testWidgets(
      'keyboard reply leaves newly focused chat alone, failure=$failure',
      (tester) async {
        final fixture = _KeyboardFixture();
        await fixture.open(tester);
        fixture.toolbar(tester).onToggleControl();
        await tester.pumpAndSettle();
        final reply = await fixture.change(tester, ViewerKeyboardMode.local);
        fixture.toolbar(tester).onToggleChat();
        await tester.pumpAndSettle();
        final input = tester.widget<EditableText>(find.byType(EditableText));
        expect(input.focusNode.hasPrimaryFocus, isTrue);
        await tester.enterText(find.byType(TextField), '本地聊天草稿');
        final capturesBefore = fixture.captures.length;
        if (failure) {
          reply.completeError(
            PlatformException(code: 'test', message: 'mode failed'),
          );
        } else {
          reply.complete();
        }
        await tester.pumpAndSettle();
        expect(input.focusNode.hasPrimaryFocus, isTrue);
        expect(input.controller.text, '本地聊天草稿');
        expect(fixture.captures.skip(capturesBefore), isNot(contains(true)));
        expect(
          ViewPreferences.load(peerId: _first.preferencesKey).keyboardMode,
          failure ? 'physical' : 'local',
        );
      },
    );
  }

  testWidgets('keyboard menu restores capture when focus has not moved', (
    tester,
  ) async {
    final fixture = _KeyboardFixture();
    await fixture.open(tester);
    fixture.toolbar(tester).onToggleControl();
    await tester.pumpAndSettle();
    final reply = Completer<void>();
    fixture.replies.add(reply);
    fixture.pending['local'] = reply;
    await tester.tap(find.byTooltip('键盘模式'));
    await tester.pumpAndSettle();
    await tester.tap(find.text('本地输入法'));
    await tester.pumpAndSettle();
    expect(fixture.requests.last, 'local');
    expect(fixture.toolbar(tester).specialKeysAvailable, isFalse);
    reply.complete();
    await tester.pumpAndSettle();
    expect(fixture.toolbar(tester).keyboardMode, ViewerKeyboardMode.local);
    expect(fixture.toolbar(tester).specialKeysAvailable, isTrue);
    expect(fixture.captures.last, isTrue);
  });
}
