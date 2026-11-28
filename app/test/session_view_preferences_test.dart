import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:chast_viewer/pages/session_page.dart';
import 'package:chast_viewer/target.dart';
import 'package:chast_viewer/trust_store.dart';
import 'package:chast_viewer/view_prefs.dart';
import 'package:chast_viewer/widgets/remote_toolbar.dart';
import 'package:chast_viewer/widgets/trackpad_speed_dialog.dart';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

void main() {
  for (final editor in ['trackpad', 'view']) {
    for (final change in [
      'none',
      'replacement',
      'pending replacement',
      'return to original',
      'cancel',
    ]) {
      testWidgets('$editor preferences remain scoped after $change', (
        tester,
      ) async {
        const first = ConnectTarget('127.0.0.1', 1);
        const second = ConnectTarget('127.0.0.1', 2);
        final target = ValueNotifier(first);
        final directory = Directory.systemTemp.createTempSync(
          'chast-view-settings-',
        );
        final pin = 'A' * 64;
        final trust = File('${directory.path}/trust.json')
          ..writeAsStringSync(
            jsonEncode({first.trustKey: pin, second.trustKey: pin}),
          );
        ViewPreferences.configPathOverride = '${directory.path}/ui.json';
        ViewPreferences.update(
          peerId: first.preferencesKey,
          trackpadSpeedPercent: 200,
        );
        ViewPreferences.update(
          peerId: second.preferencesKey,
          trackpadSpeedPercent: 300,
        );
        var starts = 0;
        Completer<void>? pendingStop;
        final messenger = tester.binding.defaultBinaryMessenger;
        const native = MethodChannel('chast/viewer');
        const gpu = MethodChannel('flutter_gpu_texture_renderer');
        messenger.setMockMethodCallHandler(gpu, (_) async => 1);
        messenger.setMockMethodCallHandler(native, (call) async {
          switch (call.method) {
            case 'stop':
              await pendingStop?.future;
              return null;
            case 'start':
              ++starts;
              return null;
            case 'status':
              return {
                'state': 'streaming',
                'width': 640,
                'height': 480,
                'sourceWidth': 640,
                'sourceHeight': 480,
                'published': 1,
                'serverFingerprint': pin,
              };
            case 'loadPassword':
              return '';
            case 'takeCompletedFiles':
              return <Object>[];
            case 'refreshRemoteCursor':
              return false;
            default:
              return null;
          }
        });
        addTearDown(() {
          messenger.setMockMethodCallHandler(native, null);
          messenger.setMockMethodCallHandler(gpu, null);
          ViewPreferences.configPathOverride = null;
          target.dispose();
          directory.deleteSync(recursive: true);
        });
        Future<void> waitForStart(int expected) async {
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
        await waitForStart(1);
        if (editor == 'trackpad') {
          tester
              .widget<RemoteToolbar>(find.byType(RemoteToolbar))
              .onEditTrackpadSpeed!();
          await tester.pumpAndSettle();
          expect(find.byType(TrackpadSpeedDialog), findsOneWidget);
          tester.widget<Slider>(find.byType(Slider)).onChanged!(500);
        } else {
          await tester.tap(find.byTooltip('视图与光标缩放'));
          await tester.pumpAndSettle();
          await tester.tap(find.text('原始大小'));
        }
        await tester.pump();
        if (change == 'replacement' ||
            change == 'return to original' ||
            change == 'pending replacement') {
          if (change == 'pending replacement') pendingStop = Completer<void>();
          target.value = second;
          await tester.pump();
          if (pendingStop == null) await waitForStart(2);
          if (change == 'return to original') {
            target.value = first;
            await tester.pump();
            await waitForStart(3);
          }
        }
        await tester.tap(find.text(change == 'cancel' ? '取消' : '应用'));
        await tester.pumpAndSettle();
        if (pendingStop != null) {
          pendingStop.complete();
          await waitForStart(2);
        }
        final savedFirst = ViewPreferences.load(peerId: first.preferencesKey);
        final savedSecond = ViewPreferences.load(peerId: second.preferencesKey);
        expect(
          savedFirst.trackpadSpeedPercent,
          editor == 'trackpad' && change == 'none' ? 500 : 200,
        );
        expect(savedSecond.trackpadSpeedPercent, 300);
        expect(savedFirst.fit, editor == 'view' && change == 'none' ? 1 : 0);
        expect(savedSecond.fit, 0);
        final active = tester.widget<RemoteToolbar>(find.byType(RemoteToolbar));
        expect(
          active.trackpadSpeedPercent,
          target.value == second ? 300 : savedFirst.trackpadSpeedPercent,
        );
        expect(active.fit.index, target.value == second ? 0 : savedFirst.fit);
        await tester.pumpWidget(const SizedBox.shrink());
        await tester.pump();
      });
    }
  }
}
