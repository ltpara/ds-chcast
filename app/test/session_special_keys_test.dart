import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:chast_viewer/pages/session_page.dart';
import 'package:chast_viewer/stream_prefs.dart';
import 'package:chast_viewer/target.dart';
import 'package:chast_viewer/trust_store.dart';
import 'package:chast_viewer/view_prefs.dart';
import 'package:chast_viewer/widgets/remote_toolbar.dart';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

const _first = ConnectTarget('127.0.0.1', 1);
const _second = ConnectTarget('127.0.0.1', 2);

class _SpecialKeysFixture {
  final target = ValueNotifier(_first);
  final keys = <Map<Object?, Object?>>[];
  final releases = <int>[];
  final keyReplies = <Completer<bool>>[];
  final stateReplies = <Completer<int>>[];
  Completer<int>? pendingState;
  Completer<bool>? pendingKey;
  Completer<bool>? pendingSas;
  int keyboardQueries = 0;
  int starts = 0;
  int modifiers = 0;
  bool inputEnabled = true;
  String state = 'streaming';

  RemoteToolbar toolbar(WidgetTester tester) =>
      tester.widget<RemoteToolbar>(find.byType(RemoteToolbar));

  Future<void> open(WidgetTester tester) async {
    final directory = Directory.systemTemp.createTempSync(
      'chast-special-keys-',
    );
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
            'inputEnabled': inputEnabled,
            'serverFingerprint': pin,
          };
        case 'loadPassword':
          return '';
        case 'takeCompletedFiles':
          return <Object>[];
        case 'refreshRemoteCursor':
          return false;
        case 'setKeyCapture':
          return true;
        case 'keyboardState':
          ++keyboardQueries;
          final reply = pendingState;
          pendingState = null;
          return reply == null ? modifiers : await reply.future;
        case 'sendInput':
          final input = call.arguments as Map<Object?, Object?>;
          if (input['kind'] != 2) return true;
          keys.add({...input, 'connection': starts});
          final reply = pendingKey;
          pendingKey = null;
          return reply == null ? true : await reply.future;
        case 'releaseInput':
          releases.add(starts);
          return true;
        case 'sendSas':
          return await pendingSas?.future ?? true;
        default:
          return null;
      }
    });
    addTearDown(() async {
      disposedTexture = Completer<void>();
      await tester.pumpWidget(const SizedBox.shrink());
      for (final reply in stateReplies) {
        if (!reply.isCompleted) reply.complete(modifiers);
      }
      for (final reply in keyReplies) {
        if (!reply.isCompleted) reply.complete(false);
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
    await enable(tester);
    keys.clear();
    releases.clear();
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

  Future<void> enable(WidgetTester tester) async {
    toolbar(tester).onToggleControl();
    await tester.pumpAndSettle();
    expect(toolbar(tester).specialKeysAvailable, isTrue);
  }

  Completer<int> delayState() {
    final reply = Completer<int>();
    stateReplies.add(reply);
    return pendingState = reply;
  }

  Completer<bool> delayKey() {
    final reply = Completer<bool>();
    keyReplies.add(reply);
    return pendingKey = reply;
  }

  Future<void> boundary(WidgetTester tester, String kind) async {
    switch (kind) {
      case 'replacement':
        target.value = _second;
        await tester.pump();
        await waitForStart(tester, 2);
        await enable(tester);
      case 'reconnect':
        state = 'ended';
        await tester.pump(const Duration(milliseconds: 300));
        await tester.pump();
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
        await enable(tester);
      case 'control restored':
        toolbar(tester).onToggleControl();
        await tester.pump();
        await enable(tester);
      case 'permission restored':
        inputEnabled = false;
        await tester.pump(const Duration(milliseconds: 300));
        await tester.pump();
        inputEnabled = true;
        await tester.pump(const Duration(milliseconds: 300));
        await tester.pump();
        await enable(tester);
      case 'chat focus':
        toolbar(tester).onToggleChat();
        await tester.pumpAndSettle();
        expect(
          tester
              .widget<EditableText>(find.byType(EditableText))
              .focusNode
              .hasPrimaryFocus,
          isTrue,
        );
      default:
        throw StateError(kind);
    }
  }
}

void main() {
  final normal = <RemoteSpecialAction, List<(int, bool, int)>>{
    RemoteSpecialAction.win: [(0xE3, true, 8), (0xE3, false, 0)],
    RemoteSpecialAction.altTab: [
      (0xE2, true, 4),
      (0x2B, true, 4),
      (0x2B, false, 4),
      (0xE2, false, 0),
    ],
    RemoteSpecialAction.altF4: [
      (0xE2, true, 4),
      (0x3D, true, 4),
      (0x3D, false, 4),
      (0xE2, false, 0),
    ],
    RemoteSpecialAction.taskManager: [
      (0xE0, true, 1),
      (0xE1, true, 3),
      (0x29, true, 3),
      (0x29, false, 3),
      (0xE1, false, 1),
      (0xE0, false, 0),
    ],
  };
  for (final entry in normal.entries) {
    testWidgets(
      'special action ${entry.key.name} sends a complete ordered chord',
      (tester) async {
        final fixture = _SpecialKeysFixture();
        await fixture.open(tester);
        fixture.toolbar(tester).onSpecialAction(entry.key);
        await tester.pumpAndSettle();
        expect(
          fixture.keys.map(
            (key) => (key['hidUsage'], key['action'] == 0, key['modifiers']),
          ),
          entry.value,
        );
        expect(fixture.releases, isEmpty);
      },
    );
  }

  for (final boundary in [
    'replacement',
    'reconnect',
    'control restored',
    'permission restored',
    'chat focus',
  ]) {
    testWidgets('pending chord state is canceled after $boundary', (
      tester,
    ) async {
      final fixture = _SpecialKeysFixture();
      await fixture.open(tester);
      final reply = fixture.delayState();
      fixture.toolbar(tester).onSpecialAction(RemoteSpecialAction.altTab);
      await tester.pump();
      expect(fixture.keyboardQueries, 1);
      await fixture.boundary(tester, boundary);
      final releasesBefore = fixture.releases.length;
      reply.complete(0);
      await tester.pumpAndSettle();
      expect(fixture.keys, isEmpty);
      expect(fixture.releases.length, releasesBefore);
    });
  }

  for (final boundary in ['replacement', 'control restored', 'chat focus']) {
    testWidgets('partially sent chord stops after $boundary', (tester) async {
      final fixture = _SpecialKeysFixture();
      await fixture.open(tester);
      final reply = fixture.delayKey();
      fixture.toolbar(tester).onSpecialAction(RemoteSpecialAction.altTab);
      await tester.pump();
      expect(fixture.keys.length, 1);
      expect(fixture.keys.single['hidUsage'], 0xE2);
      await fixture.boundary(tester, boundary);
      expect(fixture.releases, contains(1));
      final releasesBefore = fixture.releases.length;
      reply.complete(true);
      await tester.pumpAndSettle();
      expect(fixture.keys.length, 1);
      expect(
        fixture.releases.length,
        releasesBefore,
        reason: 'An old action must not release input held by a new owner.',
      );
    });
  }

  for (final failure in ['rejected', 'platform', 'missing plugin']) {
    testWidgets('chord aborts and releases input when a key is $failure', (
      tester,
    ) async {
      final fixture = _SpecialKeysFixture();
      await fixture.open(tester);
      final reply = fixture.delayKey();
      fixture.toolbar(tester).onSpecialAction(RemoteSpecialAction.altTab);
      await tester.pump();
      expect(fixture.keys.length, 1);
      if (failure == 'rejected') {
        reply.complete(false);
      } else if (failure == 'platform') {
        reply.completeError(PlatformException(code: 'test'));
      } else {
        reply.completeError(MissingPluginException('test'));
      }
      await tester.pumpAndSettle();
      expect(fixture.keys.length, 1);
      expect(fixture.releases, [1]);
    });
  }

  testWidgets('second toolbar chord waits for the first action to finish', (
    tester,
  ) async {
    final fixture = _SpecialKeysFixture();
    await fixture.open(tester);
    final reply = fixture.delayKey();
    fixture.toolbar(tester).onSpecialAction(RemoteSpecialAction.altTab);
    await tester.pump();
    expect(fixture.toolbar(tester).specialKeysAvailable, isFalse);
    fixture.toolbar(tester).onSpecialAction(RemoteSpecialAction.taskManager);
    await tester.pump();
    expect(fixture.keyboardQueries, 1);
    expect(fixture.keys.length, 1);
    reply.complete(true);
    await tester.pumpAndSettle();
    expect(fixture.keys.length, 4);
    expect(fixture.toolbar(tester).specialKeysAvailable, isTrue);
    fixture.toolbar(tester).onSpecialAction(RemoteSpecialAction.win);
    await tester.pumpAndSettle();
    expect(fixture.keys.length, 6);
  });

  testWidgets('old action completion does not finish or release a new action', (
    tester,
  ) async {
    final fixture = _SpecialKeysFixture();
    await fixture.open(tester);
    final oldReply = fixture.delayKey();
    fixture.toolbar(tester).onSpecialAction(RemoteSpecialAction.altTab);
    await tester.pump();
    await fixture.boundary(tester, 'replacement');
    final newReply = fixture.delayKey();
    fixture.toolbar(tester).onSpecialAction(RemoteSpecialAction.win);
    await tester.pump();
    final releasesBefore = fixture.releases.length;
    oldReply.complete(false);
    await tester.pumpAndSettle();
    expect(fixture.keys.length, 2);
    expect(fixture.releases.length, releasesBefore);
    expect(fixture.toolbar(tester).specialKeysAvailable, isFalse);
    newReply.complete(true);
    await tester.pumpAndSettle();
    expect(fixture.keys.length, 3);
    expect(fixture.keys.last['connection'], 2);
    expect(fixture.toolbar(tester).specialKeysAvailable, isTrue);
  });

  testWidgets('successful chord preserves physically held modifiers', (
    tester,
  ) async {
    final fixture = _SpecialKeysFixture();
    await fixture.open(tester);
    fixture.modifiers = 1;
    fixture.toolbar(tester).onSpecialAction(RemoteSpecialAction.taskManager);
    await tester.pumpAndSettle();
    expect(fixture.keys.map((key) => key['hidUsage']), [
      0xE1,
      0x29,
      0x29,
      0xE1,
    ]);
    expect(fixture.keys.last['modifiers'], 1);
    expect(fixture.releases, isEmpty);
  });

  for (final replaced in [false, true]) {
    testWidgets(
      'SAS rejection message remains with its connection, replaced=$replaced',
      (tester) async {
        final fixture = _SpecialKeysFixture();
        await fixture.open(tester);
        final reply = Completer<bool>();
        fixture.keyReplies.add(reply);
        fixture.pendingSas = reply;
        fixture.toolbar(tester).onSpecialAction(RemoteSpecialAction.sas);
        await tester.pump();
        if (replaced) await fixture.boundary(tester, 'replacement');
        reply.complete(false);
        await tester.pumpAndSettle();
        expect(
          find.textContaining('Ctrl+Alt+Del 未能排队'),
          replaced ? findsNothing : findsOneWidget,
        );
        expect(fixture.keys, isEmpty);
      },
    );
  }

  for (final replaced in [false, true]) {
    testWidgets(
      'open shortcut menu belongs to its connection, replaced=$replaced',
      (tester) async {
        final fixture = _SpecialKeysFixture();
        await fixture.open(tester);
        await tester.tap(find.byIcon(Icons.keyboard_command_key_rounded));
        await tester.pumpAndSettle();
        if (replaced) await fixture.boundary(tester, 'replacement');
        await tester.tap(find.text('Alt+Tab'));
        await tester.pumpAndSettle();
        expect(fixture.keys.length, replaced ? 0 : 4);
      },
    );
  }
}
