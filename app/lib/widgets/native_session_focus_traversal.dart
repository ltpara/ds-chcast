import 'dart:async';

import 'package:flutter/widgets.dart';

import '../viewer_bridge.dart';

/// Joins a session engine's local focus order to its native tab header.
/// Remote keyboard handling runs before focus traversal and remains unchanged.
class NativeSessionFocusTraversal extends StatefulWidget {
  const NativeSessionFocusTraversal({super.key, required this.child});

  final Widget child;

  @override
  State<NativeSessionFocusTraversal> createState() =>
      _NativeSessionFocusTraversalState();
}

class _NativeSessionFocusTraversalState
    extends State<NativeSessionFocusTraversal> {
  final FocusScopeNode _scope = FocusScopeNode(
    debugLabel: 'native-session-boundary',
    traversalEdgeBehavior: TraversalEdgeBehavior.stop,
  );
  late final _SessionTraversalPolicy _policy = _SessionTraversalPolicy(
    scope: _scope,
    leave: _leaveContent,
  );
  bool _leaving = false;
  int _request = 0;

  @override
  void initState() {
    super.initState();
    ViewerBridge.setSessionHeaderFocusHandler(_enterContent);
  }

  void _enterContent(bool reverse) {
    if (!mounted) return;
    ++_request;
    _leaving = false;
    final FocusNode? target = reverse
        ? _policy.findLastFocus(_scope, ignoreCurrentFocus: true)
        : _policy.findFirstFocus(_scope, ignoreCurrentFocus: true);
    target?.requestFocus();
  }

  void _leaveContent(FocusNode origin, bool reverse) {
    if (_leaving) return;
    _leaving = true;
    final int request = ++_request;
    unawaited(() async {
      final bool moved = await ViewerBridge.focusSessionHeader(
        reverse: reverse,
      );
      if (!mounted || request != _request) return;
      _leaving = false;
      if (!moved && origin.hasPrimaryFocus) {
        // Unsupported embedders or a rejected native request keep the normal
        // local wraparound. Do not steal focus after another control took it.
        _enterContent(reverse);
      }
    }());
  }

  @override
  void dispose() {
    ++_request;
    ViewerBridge.setSessionHeaderFocusHandler(null);
    _scope.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) => FocusTraversalGroup(
    policy: _policy,
    child: FocusScope(node: _scope, child: widget.child),
  );
}

class _SessionTraversalPolicy extends ReadingOrderTraversalPolicy {
  _SessionTraversalPolicy({required this.scope, required this.leave});

  final FocusScopeNode scope;
  final void Function(FocusNode, bool) leave;

  @override
  bool next(FocusNode currentNode) {
    if (super.next(currentNode)) return true;
    if (currentNode.nearestScope != scope) return false;
    leave(currentNode, false);
    return true;
  }

  @override
  bool previous(FocusNode currentNode) {
    if (super.previous(currentNode)) return true;
    if (currentNode.nearestScope != scope) return false;
    leave(currentNode, true);
    return true;
  }
}
