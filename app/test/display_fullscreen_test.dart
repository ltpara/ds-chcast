import 'dart:async';
import 'dart:io';

import 'package:chast_viewer/pages/display_window_page.dart';
import 'package:chast_viewer/view_prefs.dart';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

class _FullscreenFixture {
  bool fullscreen = false;
  bool reject = false;
  Object? error;
  Completer<bool>? pending;
  final requests = <bool>[];

  Future<void> open(WidgetTester tester) async {
    final directory = Directory.systemTemp.createTempSync('chast-fullscreen-');
    ViewPreferences.configPathOverride = '${directory.path}/ui.json';
    tester.view.physicalSize = const Size(1200, 800);
    tester.view.devicePixelRatio = 1;
    final messenger = tester.binding.defaultBinaryMessenger;
    const native = MethodChannel('chast/viewer');
    const gpu = MethodChannel('flutter_gpu_texture_renderer');
    messenger.setMockMethodCallHandler(gpu, (call) async => 1);
    messenger.setMockMethodCallHandler(native, (call) async {
      switch (call.method) {
        case 'status':
          return {'state': 'streaming', 'fullscreen': fullscreen};
        case 'setFullscreen':
          requests.add(call.arguments as bool);
          if (error != null) throw error!;
          if (pending != null) return await pending!.future;
          if (!reject) fullscreen = call.arguments as bool;
          return fullscreen;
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
                'originX': 0,
                'originY': 0,
                'published': 1,
                'ready': true,
                'bound': true,
              },
            ],
          };
        case 'takeDisplayCursors':
          return [];
        case 'bindDisplayOutput':
          return true;
        default:
          return null;
      }
    });
    addTearDown(() async {
      if (pending != null && !pending!.isCompleted) pending!.complete(false);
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
    await poll(tester);
  }

  Future<void> poll(WidgetTester tester) async {
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 250));
    await tester.pump();
  }
}

void main() {
  testWidgets(
    'display fullscreen follows native state and toggles the actual window',
    (tester) async {
      final fixture = _FullscreenFixture()..fullscreen = true;
      await fixture.open(tester);
      expect(find.byTooltip('退出全屏'), findsOneWidget);
      await tester.tap(find.byTooltip('退出全屏'));
      await tester.pump();
      expect(fixture.requests, [false]);
      expect(find.byTooltip('全屏'), findsOneWidget);
      fixture.fullscreen = true;
      await fixture.poll(tester);
      expect(find.byTooltip('退出全屏'), findsOneWidget);
      fixture.fullscreen = false;
      await fixture.poll(tester);
      expect(find.byTooltip('全屏'), findsOneWidget);
    },
  );

  testWidgets(
    'display fullscreen uses the returned state when native resize is rejected',
    (tester) async {
      final fixture = _FullscreenFixture()..reject = true;
      await fixture.open(tester);
      await tester.tap(find.byTooltip('全屏'));
      await tester.pump();
      expect(fixture.requests, [true]);
      expect(find.byIcon(Icons.fullscreen), findsOneWidget);
      expect(find.byTooltip('退出全屏'), findsNothing);
    },
  );

  testWidgets('display fullscreen reports native errors and allows retry', (
    tester,
  ) async {
    final fixture = _FullscreenFixture()
      ..error = PlatformException(
        code: 'window_failed',
        message: 'Window resize failed',
      );
    await fixture.open(tester);
    await tester.tap(find.byTooltip('全屏'));
    await tester.pump();
    expect(tester.takeException(), isNull);
    expect(find.text('Window resize failed'), findsOneWidget);
    fixture.error = null;
    await tester.tap(find.byTooltip('全屏'));
    await tester.pump();
    expect(find.byTooltip('退出全屏'), findsOneWidget);
  });

  testWidgets(
    'display fullscreen ignores completion after disposal and blocks duplicate requests',
    (tester) async {
      final fixture = _FullscreenFixture()..pending = Completer<bool>();
      await fixture.open(tester);
      await tester.tap(find.byTooltip('全屏'));
      await tester.pump();
      await tester.tap(find.byTooltip('全屏'));
      await tester.pump();
      expect(fixture.requests, [true]);
      await tester.pumpWidget(const SizedBox.shrink());
      fixture.pending!.complete(true);
      await tester.pump();
      expect(tester.takeException(), isNull);
    },
  );
}
