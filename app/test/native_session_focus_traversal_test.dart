import 'dart:async';

import 'package:chast_viewer/widgets/native_session_focus_traversal.dart';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();
  const channel = MethodChannel('chast/viewer');
  final messenger =
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;
  final calls = <MethodCall>[];
  late FocusNode first;
  late FocusNode last;
  late FocusScopeNode nestedNode;

  setUp(() {
    first = FocusNode(debugLabel: 'first');
    last = FocusNode(debugLabel: 'last');
    nestedNode = FocusScopeNode(debugLabel: 'nested');
    calls.clear();
    messenger.setMockMethodCallHandler(channel, (call) async {
      calls.add(call);
      return true;
    });
  });

  tearDown(() {
    first.dispose();
    last.dispose();
    nestedNode.dispose();
    messenger.setMockMethodCallHandler(channel, null);
  });

  Widget controls({
    bool nestedScope = false,
    bool handlesTab = false,
    FocusNode? middle,
    TraversalEdgeBehavior nestedEdge = TraversalEdgeBehavior.closedLoop,
  }) {
    Widget child = Column(
      children: [
        TextButton(
          focusNode: first,
          onPressed: () {},
          child: const Text('First'),
        ),
        if (middle != null)
          TextButton(
            focusNode: middle,
            onPressed: () {},
            child: const Text('Middle'),
          ),
        TextButton(
          focusNode: last,
          onPressed: () {},
          child: const Text('Last'),
        ),
      ],
    );
    if (handlesTab) {
      child = Focus(
        canRequestFocus: false,
        onKeyEvent: (_, event) => event.logicalKey == LogicalKeyboardKey.tab
            ? KeyEventResult.handled
            : KeyEventResult.ignored,
        child: child,
      );
    }
    if (nestedScope) {
      nestedNode.traversalEdgeBehavior = nestedEdge;
      child = FocusScope(node: nestedNode, child: child);
    }
    return MaterialApp(
      home: Scaffold(body: NativeSessionFocusTraversal(child: child)),
    );
  }

  Future<void> tab(WidgetTester tester, {bool reverse = false}) async {
    if (reverse) await tester.sendKeyDownEvent(LogicalKeyboardKey.shiftLeft);
    await tester.sendKeyEvent(LogicalKeyboardKey.tab);
    if (reverse) await tester.sendKeyUpEvent(LogicalKeyboardKey.shiftLeft);
    await tester.pump();
  }

  Future<void> enterFromHeader(WidgetTester tester, bool reverse) async {
    final done = Completer<void>();
    messenger.handlePlatformMessage(
      channel.name,
      const StandardMethodCodec().encodeMethodCall(
        MethodCall('sessionHeaderContentFocus', reverse),
      ),
      (_) => done.complete(),
    );
    await done.future;
    await tester.pump();
  }

  testWidgets('only the local traversal edges request native header focus', (
    tester,
  ) async {
    await tester.pumpWidget(controls());
    first.requestFocus();
    await tester.pump();

    await tab(tester);
    expect(last.hasPrimaryFocus, isTrue);
    expect(calls, isEmpty);
    await tab(tester);
    expect(calls.single.method, 'focusSessionHeader');
    expect(calls.single.arguments, isFalse);

    calls.clear();
    await tab(tester, reverse: true);
    expect(first.hasPrimaryFocus, isTrue);
    expect(calls, isEmpty);
    await tab(tester, reverse: true);
    expect(calls.single.method, 'focusSessionHeader');
    expect(calls.single.arguments, isTrue);
  });

  for (final result in ['rejected', 'missing', 'error']) {
    testWidgets('$result native bridge preserves local wraparound', (
      tester,
    ) async {
      messenger.setMockMethodCallHandler(channel, (call) async {
        if (result == 'missing') throw MissingPluginException();
        if (result == 'error') throw PlatformException(code: 'unavailable');
        return false;
      });
      await tester.pumpWidget(controls());
      last.requestFocus();
      await tester.pump();

      await tab(tester);
      expect(first.hasPrimaryFocus, isTrue);
      await tab(tester, reverse: true);
      expect(last.hasPrimaryFocus, isTrue);
    });
  }

  testWidgets('native entry chooses first or last independently of old focus', (
    tester,
  ) async {
    await tester.pumpWidget(controls());
    last.requestFocus();
    await tester.pump();
    await enterFromHeader(tester, false);
    expect(first.hasPrimaryFocus, isTrue);
    await enterFromHeader(tester, true);
    expect(last.hasPrimaryFocus, isTrue);
    expect(calls, isEmpty);
  });

  testWidgets('a nested local scope retains its own traversal loop', (
    tester,
  ) async {
    await tester.pumpWidget(controls(nestedScope: true));
    last.requestFocus();
    await tester.pump();
    await tab(tester);
    expect(first.hasPrimaryFocus, isTrue);
    await tab(tester, reverse: true);
    expect(last.hasPrimaryFocus, isTrue);
    expect(calls, isEmpty);
  });

  testWidgets('Tab handled by the remote view does not escape to the header', (
    tester,
  ) async {
    await tester.pumpWidget(controls(handlesTab: true));
    last.requestFocus();
    await tester.pump();
    await tab(tester);
    await tab(tester, reverse: true);
    expect(last.hasPrimaryFocus, isTrue);
    expect(calls, isEmpty);
  });

  testWidgets('a stopped nested scope does not escape through the parent', (
    tester,
  ) async {
    await tester.pumpWidget(
      controls(nestedScope: true, nestedEdge: TraversalEdgeBehavior.stop),
    );
    last.requestFocus();
    await tester.pump();
    await tab(tester);
    expect(last.hasPrimaryFocus, isTrue);
    expect(calls, isEmpty);
  });

  testWidgets('pending native requests are coalesced and do not steal focus', (
    tester,
  ) async {
    final response = Completer<bool>();
    final middle = FocusNode(debugLabel: 'middle');
    addTearDown(middle.dispose);
    messenger.setMockMethodCallHandler(channel, (call) {
      calls.add(call);
      return response.future;
    });
    await tester.pumpWidget(controls(middle: middle));
    last.requestFocus();
    await tester.pump();
    await tab(tester);
    await tab(tester);
    expect(calls, hasLength(1));

    middle.requestFocus();
    await tester.pump();
    response.complete(false);
    await tester.pump();
    expect(middle.hasPrimaryFocus, isTrue);
    expect(tester.takeException(), isNull);
  });

  testWidgets('a late rejection cannot undo a newer native focus entry', (
    tester,
  ) async {
    final response = Completer<bool>();
    messenger.setMockMethodCallHandler(channel, (_) => response.future);
    await tester.pumpWidget(controls());
    last.requestFocus();
    await tester.pump();
    await tab(tester);
    await enterFromHeader(tester, true);
    response.complete(false);
    await tester.pump();
    expect(last.hasPrimaryFocus, isTrue);
  });

  testWidgets('disposal while leaving ignores late native responses', (
    tester,
  ) async {
    final response = Completer<bool>();
    messenger.setMockMethodCallHandler(channel, (_) => response.future);
    await tester.pumpWidget(controls());
    last.requestFocus();
    await tester.pump();
    await tab(tester);
    await tester.pumpWidget(const SizedBox());
    response.complete(false);
    await tester.pump();
    expect(tester.takeException(), isNull);
  });
}
