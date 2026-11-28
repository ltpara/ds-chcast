import 'dart:convert';
import 'dart:io';

import 'package:chast_viewer/pages/session_page.dart';
import 'package:chast_viewer/stream_prefs.dart';
import 'package:chast_viewer/target.dart';
import 'package:chast_viewer/trust_store.dart';
import 'package:chast_viewer/view_prefs.dart';
import 'package:chast_viewer/widgets/remote_toolbar.dart';
import 'package:chast_viewer/widgets/send_text_dialog.dart';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

class _SessionFixture {
  final target = ValueNotifier(const ConnectTarget('127.0.0.1', 1));
  final sent = <String>[];
  int starts = 0;
  bool inputEnabled = true;
  String state = 'streaming';
  late Directory directory;

  RemoteToolbar toolbar(WidgetTester tester) =>
      tester.widget<RemoteToolbar>(find.byType(RemoteToolbar));

  Future<void> open(WidgetTester tester) async {
    directory = Directory.systemTemp.createTempSync('chast-send-text-');
    final pin = 'A' * 64;
    final trust = File('${directory.path}/trust.json')
      ..writeAsStringSync(
        jsonEncode({
          target.value.trustKey: pin,
          const ConnectTarget('127.0.0.1', 2).trustKey: pin,
        }),
      );
    StreamPreferences.configPathOverride = '${directory.path}/preferences.json';
    ViewPreferences.configPathOverride = '${directory.path}/preferences.json';
    final messenger = tester.binding.defaultBinaryMessenger;
    messenger.setMockMethodCallHandler(
      const MethodChannel('flutter_gpu_texture_renderer'),
      (_) async => 1,
    );
    messenger.setMockMethodCallHandler(const MethodChannel('chast/viewer'), (
      call,
    ) async {
      switch (call.method) {
        case 'start':
          ++starts;
          state = 'streaming';
          return null;
        case 'status':
          return <String, Object>{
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
        case 'sendText':
          sent.add(call.arguments as String);
          return true;
        default:
          return null;
      }
    });
    addTearDown(() {
      messenger.setMockMethodCallHandler(
        const MethodChannel('chast/viewer'),
        null,
      );
      messenger.setMockMethodCallHandler(
        const MethodChannel('flutter_gpu_texture_renderer'),
        null,
      );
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
    toolbar(tester).onToggleControl();
    await tester.pump();
    expect(toolbar(tester).specialKeysAvailable, isTrue);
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

  Future<void> draft(WidgetTester tester) async {
    toolbar(tester).onSendText();
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 300));
    expect(find.byType(SendTextDialog), findsOneWidget);
    await tester.enterText(find.byType(TextField), '  草稿🙂\n第二行  ');
  }

  Future<void> confirm(WidgetTester tester) async {
    await tester.tap(
      find.descendant(
        of: find.byType(SendTextDialog),
        matching: find.text('发送'),
      ),
    );
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 300));
  }

  Future<void> close(WidgetTester tester) async {
    await tester.pumpWidget(const SizedBox.shrink());
    await tester.pump();
  }
}

void main() {
  testWidgets('send-text entry refuses when local control is disabled', (
    tester,
  ) async {
    final fixture = _SessionFixture();
    await fixture.open(tester);
    fixture.toolbar(tester).onToggleControl();
    await tester.pump();
    fixture.toolbar(tester).onSendText();
    await tester.pump(const Duration(milliseconds: 300));
    expect(find.byType(SendTextDialog), findsNothing);
    expect(fixture.sent, isEmpty);
    await fixture.close(tester);
  });

  testWidgets(
    'text confirmation preserves Unicode and whitespace for the same connection',
    (tester) async {
      final fixture = _SessionFixture();
      await fixture.open(tester);
      await fixture.draft(tester);
      expect(fixture.sent, isEmpty);
      await fixture.confirm(tester);
      expect(fixture.sent, ['  草稿🙂\n第二行  ']);
      expect(find.byType(SendTextDialog), findsNothing);
      await fixture.close(tester);
    },
  );

  testWidgets('text confirmation refuses when local control was disabled', (
    tester,
  ) async {
    final fixture = _SessionFixture();
    await fixture.open(tester);
    await fixture.draft(tester);
    fixture.toolbar(tester).onToggleControl();
    await tester.pump();
    await fixture.confirm(tester);
    expect(fixture.sent, isEmpty);
    expect(find.byType(SendTextDialog), findsOneWidget);
    expect(find.textContaining('发送失败'), findsOneWidget);
    await fixture.close(tester);
  });

  testWidgets('text confirmation rechecks host input revocation', (
    tester,
  ) async {
    final fixture = _SessionFixture();
    await fixture.open(tester);
    await fixture.draft(tester);
    fixture.inputEnabled = false;
    await tester.pump(const Duration(milliseconds: 300));
    await tester.pump();
    expect(fixture.toolbar(tester).specialKeysAvailable, isFalse);
    await fixture.confirm(tester);
    expect(fixture.sent, isEmpty);
    expect(find.byType(SendTextDialog), findsOneWidget);
    await fixture.close(tester);
  });

  testWidgets('an old text draft cannot send to the replacement connection', (
    tester,
  ) async {
    final fixture = _SessionFixture();
    await fixture.open(tester);
    await fixture.draft(tester);
    fixture.target.value = const ConnectTarget('127.0.0.1', 2);
    await tester.pump();
    await fixture.waitForStart(tester, 2);
    fixture.toolbar(tester).onToggleControl();
    await tester.pump();
    expect(fixture.toolbar(tester).specialKeysAvailable, isTrue);
    await fixture.confirm(tester);
    expect(fixture.sent, isEmpty);
    expect(find.byType(SendTextDialog), findsOneWidget);
    await fixture.close(tester);
  });

  testWidgets(
    'an old text draft cannot send after reconnecting the same host',
    (tester) async {
      final fixture = _SessionFixture();
      await fixture.open(tester);
      await fixture.draft(tester);
      fixture.state = 'ended';
      await tester.pump(const Duration(milliseconds: 300));
      await tester.pump();
      // Simulate a lifecycle reconnect while the dialog still owns the route.
      final reconnect = tester.widget<FilledButton>(
        find.ancestor(
          of: find.text('重新连接', skipOffstage: false),
          matching: find.byType(FilledButton, skipOffstage: false),
        ),
      );
      expect(reconnect.onPressed, isNotNull);
      reconnect.onPressed!();
      await tester.pump();
      await fixture.waitForStart(tester, 2);
      fixture.toolbar(tester).onToggleControl();
      await tester.pump();
      expect(fixture.toolbar(tester).specialKeysAvailable, isTrue);
      await fixture.confirm(tester);
      expect(fixture.sent, isEmpty);
      expect(find.byType(SendTextDialog), findsOneWidget);
      await fixture.close(tester);
    },
  );
}
