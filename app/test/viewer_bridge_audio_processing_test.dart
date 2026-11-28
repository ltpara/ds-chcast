import 'package:chast_viewer/viewer_bridge.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();
  const channel = MethodChannel('chast/viewer');
  final messenger =
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;
  final calls = <MethodCall>[];
  bool? reply = true;
  setUp(() {
    reply = true;
    calls.clear();
    messenger.setMockMethodCallHandler(channel, (call) async {
      calls.add(call);
      return reply;
    });
  });
  tearDown(() => messenger.setMockMethodCallHandler(channel, null));

  for (final setting in ['aec', 'noiseSuppression']) {
    for (final enabled in [false, true]) {
      test('sends only $setting=$enabled', () async {
        expect(
          await ViewerBridge.setAudioProcessing(
            aec: setting == 'aec' ? enabled : null,
            noiseSuppression: setting == 'noiseSuppression' ? enabled : null,
          ),
          isTrue,
        );
        expect(calls.single.method, 'setAudioProcessing');
        expect(calls.single.arguments, {setting: enabled});
      });
    }
  }
  test('preserves callers that explicitly set both choices', () async {
    await ViewerBridge.setAudioProcessing(aec: false, noiseSuppression: true);
    expect(calls.single.arguments, {'aec': false, 'noiseSuppression': true});
  });
  test('rejects empty update without calling native', () async {
    await expectLater(ViewerBridge.setAudioProcessing(), throwsArgumentError);
    expect(calls, isEmpty);
  });
  for (final nativeReply in [false, null]) {
    test('reports rejected native update $nativeReply', () async {
      reply = nativeReply;
      expect(await ViewerBridge.setAudioProcessing(aec: true), isFalse);
    });
  }
}
