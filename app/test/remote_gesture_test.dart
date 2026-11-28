import 'package:flutter/gestures.dart';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:chast_viewer/viewer_bridge.dart';
import 'package:chast_viewer/view_scroll.dart';
import 'package:chast_viewer/widgets/remote_view.dart';

typedef GestureSample = (Offset, bool, int, int);

void main() {
  final gestures = <GestureSample>[];
  final hoverPositions = <Offset>[];
  final scrollDeltas = <Offset>[];
  Widget view({
    bool enabled = true,
    int trackpadSpeedPercent = 100,
    ViewFit fit = ViewFit.adaptive,
    ViewScrollStyle scrollStyle = ViewScrollStyle.scrollbar,
    int textureId = 1,
    int sourceWidth = 1600,
    bool drawEnabled = false,
  }) => MaterialApp(
    home: Center(
      child: SizedBox(
        width: 400,
        height: 300,
        child: RemoteView(
          textureId: textureId,
          videoWidth: 800,
          videoHeight: 600,
          sourceWidth: sourceWidth,
          sourceHeight: 1200,
          fit: fit,
          captureInput: enabled,
          drawEnabled: drawEnabled,
          trackpadSpeedPercent: trackpadSpeedPercent,
          scrollStyle: scrollStyle,
          onGesture: (p, z, x, y) => gestures.add((p, z, x, y)),
          onHover: (p, _) => hoverPositions.add(p),
          onScroll: (p, delta) => scrollDeltas.add(delta),
        ),
      ),
    ),
  );

  setUp(gestures.clear);
  setUp(hoverPositions.clear);
  setUp(scrollDeltas.clear);

  testWidgets('wheel remains a remote gesture in edge mode', (tester) async {
    await tester.pumpWidget(
      view(fit: ViewFit.original, scrollStyle: ViewScrollStyle.edge),
    );
    final rect = tester.getRect(find.byType(RemoteView));
    final mouse = await tester.createGesture(kind: PointerDeviceKind.mouse);
    await mouse.moveTo(rect.center);
    await tester.pump();
    await tester.sendEventToBinding(
      PointerScrollEvent(
        device: 1,
        position: rect.center,
        scrollDelta: const Offset(0, 120),
      ),
    );
    await tester.pump();
    expect(scrollDeltas, <Offset>[const Offset(0, 120)]);
  });

  testWidgets('auto scrolling reprojects hover into the moved frame', (
    tester,
  ) async {
    await tester.pumpWidget(
      view(fit: ViewFit.original, scrollStyle: ViewScrollStyle.auto),
    );
    final rect = tester.getRect(find.byType(RemoteView));
    final mouse = await tester.createGesture(kind: PointerDeviceKind.mouse);
    await mouse.moveTo(rect.center);
    await tester.pump();
    expect(hoverPositions, isNotEmpty);
    expect(hoverPositions.last.dx, greaterThan(400));
  });

  testWidgets(
    'edge scrolling moves the frame while the pointer is held still',
    (tester) async {
      await tester.pumpWidget(
        view(fit: ViewFit.original, scrollStyle: ViewScrollStyle.edge),
      );
      final rect = tester.getRect(find.byType(RemoteView));
      final mouse = await tester.createGesture(kind: PointerDeviceKind.mouse);
      await mouse.moveTo(Offset(rect.right - 15, rect.center.dy));
      await tester.pump();
      for (var i = 0; i < 12; i++) {
        await tester.pump(const Duration(milliseconds: 20));
      }
      expect(hoverPositions, isNotEmpty);
      expect(hoverPositions.last.dx, greaterThan(800));
    },
  );

  testWidgets(
    'trackpad pan preserves both axes and captured desktop coordinates',
    (tester) async {
      await tester.pumpWidget(view());
      final anchor = tester.getCenter(find.byType(Texture));
      final trackpad = await tester.createGesture(
        kind: PointerDeviceKind.trackpad,
      );
      await trackpad.panZoomStart(anchor);
      await trackpad.panZoomUpdate(anchor, pan: const Offset(53, -53));
      expect(gestures, [(const Offset(800, 600), false, -120, -120)]);
      await trackpad.panZoomEnd();
    },
  );

  testWidgets('inactive hover cannot restart edge scrolling', (tester) async {
    tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.resumed);
    addTearDown(
      () => tester.binding.handleAppLifecycleStateChanged(
        AppLifecycleState.resumed,
      ),
    );
    await tester.pumpWidget(
      view(fit: ViewFit.original, scrollStyle: ViewScrollStyle.edge),
    );
    final rect = tester.getRect(find.byType(RemoteView));
    final mouse = await tester.createGesture(kind: PointerDeviceKind.mouse);
    await mouse.moveTo(Offset(rect.right - 15, rect.center.dy));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 20));
    expect(tester.getTopLeft(find.byType(Texture)).dx, lessThan(rect.left));

    tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.inactive);
    await tester.pump();
    final paused = tester.getTopLeft(find.byType(Texture));
    await mouse.moveTo(Offset(rect.right - 10, rect.center.dy));
    for (var i = 0; i < 3; ++i) {
      await tester.pump(const Duration(milliseconds: 20));
    }
    expect(tester.getTopLeft(find.byType(Texture)), paused);

    tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.resumed);
    for (var i = 0; i < 3; ++i) {
      await tester.pump(const Duration(milliseconds: 20));
    }
    expect(tester.getTopLeft(find.byType(Texture)), paused);
    await mouse.moveTo(Offset(rect.right - 5, rect.center.dy));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 20));
    expect(tester.getTopLeft(find.byType(Texture)).dx, lessThan(paused.dx));
    await mouse.removePointer();
  });

  testWidgets('trackpad speed scales pan but leaves pinch zoom unchanged', (
    tester,
  ) async {
    await tester.pumpWidget(view(trackpadSpeedPercent: 200));
    final anchor = tester.getCenter(find.byType(Texture));
    final trackpad = await tester.createGesture(
      kind: PointerDeviceKind.trackpad,
    );
    await trackpad.panZoomStart(anchor);
    await trackpad.panZoomUpdate(anchor, pan: const Offset(53, -53));
    expect(gestures, [(const Offset(800, 600), false, -240, -240)]);

    await trackpad.panZoomUpdate(anchor, scale: 1.12);
    expect(gestures.last, (const Offset(800, 600), true, 0, 120));
    await trackpad.panZoomEnd();
  });

  testWidgets('trackpad speed scales fractional movement before rounding', (
    tester,
  ) async {
    await tester.pumpWidget(view(trackpadSpeedPercent: 50));
    final anchor = tester.getCenter(find.byType(Texture));
    final trackpad = await tester.createGesture(
      kind: PointerDeviceKind.trackpad,
    );
    await trackpad.panZoomStart(anchor);
    await trackpad.panZoomUpdate(anchor, pan: const Offset(53, 0));
    expect(gestures, [(const Offset(800, 600), false, -60, 0)]);
    await trackpad.panZoomEnd();
  });

  testWidgets('pinch accumulates small updates and stops after gesture end', (
    tester,
  ) async {
    await tester.pumpWidget(view());
    final anchor = tester.getCenter(find.byType(Texture));
    final trackpad = await tester.createGesture(
      kind: PointerDeviceKind.trackpad,
    );
    await trackpad.panZoomStart(anchor);
    await trackpad.panZoomUpdate(anchor, scale: 1.04);
    expect(gestures, isEmpty);
    await trackpad.panZoomUpdate(anchor, scale: 1.12, pan: const Offset(0, 20));
    expect(gestures.single, (const Offset(800, 600), true, 0, 120));
    await trackpad.panZoomEnd();
    // A new pan must have neither zoom state nor fractional zoom remainder.
    await trackpad.panZoomStart(anchor);
    await trackpad.panZoomUpdate(anchor, pan: const Offset(0, 53));
    expect(gestures.last, (const Offset(800, 600), false, 0, 120));
    await trackpad.panZoomEnd();
  });

  testWidgets('revoking control discards the in-progress gesture', (
    tester,
  ) async {
    await tester.pumpWidget(view());
    final anchor = tester.getCenter(find.byType(Texture));
    final trackpad = await tester.createGesture(
      kind: PointerDeviceKind.trackpad,
    );
    await trackpad.panZoomStart(anchor);
    await tester.pumpWidget(view(enabled: false));
    await trackpad.panZoomUpdate(anchor, scale: 2);
    await tester.pumpWidget(view());
    await trackpad.panZoomUpdate(anchor, scale: 3);
    await trackpad.panZoomEnd();
    expect(gestures, isEmpty);
  });

  testWidgets('window inactivity cancels the current trackpad gesture', (
    tester,
  ) async {
    tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.resumed);
    addTearDown(
      () => tester.binding.handleAppLifecycleStateChanged(
        AppLifecycleState.resumed,
      ),
    );
    await tester.pumpWidget(view());
    final anchor = tester.getCenter(find.byType(Texture));
    final trackpad = await tester.createGesture(
      kind: PointerDeviceKind.trackpad,
    );
    await trackpad.panZoomStart(anchor);
    await trackpad.panZoomUpdate(anchor, pan: const Offset(0, 53));
    expect(gestures, hasLength(1));
    gestures.clear();
    tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.inactive);
    await tester.pump();
    await trackpad.panZoomUpdate(anchor, pan: const Offset(0, 106));
    expect(
      gestures,
      isEmpty,
      reason: 'inactive window must not continue its old gesture',
    );
    tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.resumed);
    await tester.pump();
    await trackpad.panZoomUpdate(anchor, pan: const Offset(0, 159));
    await trackpad.panZoomEnd();
    expect(
      gestures,
      isEmpty,
      reason: 'returning does not revive a cancelled gesture',
    );
    await trackpad.panZoomStart(anchor);
    await trackpad.panZoomUpdate(anchor, pan: const Offset(0, 53));
    await trackpad.panZoomEnd();
    expect(gestures.single, (const Offset(800, 600), false, 0, 120));
  });

  testWidgets(
    'a trackpad gesture starting while inactive stays rejected on return',
    (tester) async {
      tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.resumed);
      addTearDown(
        () => tester.binding.handleAppLifecycleStateChanged(
          AppLifecycleState.resumed,
        ),
      );
      await tester.pumpWidget(view());
      final anchor = tester.getCenter(find.byType(Texture));
      final trackpad = await tester.createGesture(
        kind: PointerDeviceKind.trackpad,
      );
      tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.inactive);
      await tester.pump();
      await trackpad.panZoomStart(anchor);
      tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.resumed);
      await tester.pump();
      await trackpad.panZoomUpdate(anchor, scale: 1.2);
      await trackpad.panZoomEnd();
      expect(gestures, isEmpty);
    },
  );

  for (final boundary in ['texture', 'source dimensions', 'annotation']) {
    testWidgets('$boundary change cancels the old trackpad gesture', (
      tester,
    ) async {
      await tester.pumpWidget(view());
      final anchor = tester.getCenter(find.byType(Texture));
      final trackpad = await tester.createGesture(
        kind: PointerDeviceKind.trackpad,
      );
      await trackpad.panZoomStart(anchor);
      await trackpad.panZoomUpdate(anchor, scale: 1.04);
      expect(gestures, isEmpty);
      await tester.pumpWidget(
        view(
          textureId: boundary == 'texture' ? 2 : 1,
          sourceWidth: boundary == 'source dimensions' ? 1920 : 1600,
          drawEnabled: boundary == 'annotation',
        ),
      );
      if (boundary == 'annotation') await tester.pumpWidget(view());
      await trackpad.panZoomUpdate(anchor, scale: 1.2);
      await trackpad.panZoomEnd();
      expect(gestures, isEmpty);
      await trackpad.panZoomStart(anchor);
      await trackpad.panZoomUpdate(anchor, pan: const Offset(0, 53));
      await trackpad.panZoomEnd();
      expect(gestures.single.$2, isFalse);
      expect(gestures.single.$4, 120);
    });
  }

  test('gesture bridge preserves the physical modifier bitmap', () async {
    const channel = MethodChannel('chast/viewer');
    final messenger =
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;
    messenger.setMockMethodCallHandler(channel, (call) async {
      expect(call.method, 'sendInput');
      expect(call.arguments, {
        'kind': 5,
        'action': 1,
        'buttons': 0,
        'x': 0,
        'y': -120,
        'modifiers': 2,
      });
      return true;
    });
    addTearDown(() => messenger.setMockMethodCallHandler(channel, null));
    expect(
      await ViewerBridge.sendGesture(zoom: true, y: -120, modifiers: 2),
      isTrue,
    );
  });
}
