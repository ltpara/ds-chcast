import 'dart:async';
import 'dart:io';

import 'package:flutter/gestures.dart';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';

import '../display_stream_controller.dart';
import '../l10n.dart';
import '../remote_pointer.dart';
import '../recording_upload_queue.dart';
import '../annotation_ink.dart';
import '../annotation_stroke_controller.dart';
import '../session_window.dart';
import '../theme.dart';
import '../trackpad_speed.dart';
import '../viewer_bridge.dart';
import '../view_prefs.dart';
import '../view_scale.dart';
import '../view_scroll.dart';
import '../widgets/keyboard_mode_button.dart';
import '../widgets/display_stream_view.dart';
import '../widgets/display_recovery_notice.dart';
import '../widgets/remote_view.dart';
import '../widgets/view_scale_controls.dart';

enum _DisplayMicrophoneSetting { aec, noiseSuppression }

/// The runner supplies the existing session. This engine owns only its texture
/// and local input state; authentication and reconnect stay in the parent.
class DisplayWindowPage extends StatefulWidget {
  const DisplayWindowPage({
    super.key,
    required this.streamId,
    this.peerId = '',
    this.recordingUploadContext,
    this.recordingUploadQueue,
  });
  final int streamId;

  /// Owner's per-device preference key, passed by the window that opened this
  /// one so input handling matches the main session.
  final String peerId;
  final RecordingUploadContext? recordingUploadContext;
  final RecordingUploadQueueStore? recordingUploadQueue;

  @override
  State<DisplayWindowPage> createState() => _DisplayWindowPageState();
}

class _DisplayWindowPageState extends State<DisplayWindowPage>
    with WidgetsBindingObserver {
  final _displays = DisplayStreamController();
  final _focus = FocusNode();
  final _contacts = RemoteContactTracker();
  late final RecordingUploadQueueStore _recordingUploadQueue =
      widget.recordingUploadQueue ?? RecordingUploadQueueStore();
  ViewerStatus _status = const ViewerStatus();
  Timer? _timer;
  bool _polling = false, _closing = false;
  bool _audioChanging = false;
  bool _microphoneChanging = false;
  bool _voiceChanging = false;
  bool _recordingChanging = false;
  bool _audioMenuChanging = false;
  bool _microphoneMenuChanging = false;
  String _recordErrorSeen = '';
  bool _control = false, _nativeKeys = false, _capture = false;
  int _captureGeneration = 0;
  bool _localKeyboardUnavailable = false;
  bool _fullscreen = false;
  bool _fullscreenChanging = false;
  ViewerKeyboardMode _keyboardMode = ViewerKeyboardMode.physical;
  bool _keyboardChanging = false;
  ViewFit _fit = ViewFit.adaptive;
  int _zoomPercent = defaultViewZoomPercent;
  int _cursorZoomPercent = defaultCursorZoomPercent;
  int _trackpadSpeedPercent = kDefaultTrackpadSpeedPercent;
  ViewScrollStyle _scrollStyle = defaultViewScrollStyle;
  int _scrollEdge = defaultViewScrollEdge;
  MouseMapping _mouseMapping = const MouseMapping();
  // Same per-device preference as the session window: the hint is draw-only,
  // so it keeps working while remote control is off.
  bool _showMyCursor = false;
  bool _cursorHintOnHost = false;
  int _cursorHintSentMs = 0;
  static const int _cursorHintIntervalMs = 33;
  bool _annotationMode = false;
  final AnnotationStrokeController _annotation = AnnotationStrokeController(
    sender: (int action, int strokeId, List<ViewerAnnotationPoint> points) =>
        ViewerBridge.sendAnnotation(
          action: action,
          strokeId: strokeId,
          points: <Map<String, int>>[for (final point in points) point.toMap()],
        ),
  );
  final ViewerAnnotationInk _annotationInk = ViewerAnnotationInk();
  final Map<int, int> _remoteButtons = <int, int>{};
  String _error = '';
  double _wheelX = 0, _wheelY = 0;
  int _buttons = 0;
  int? _pen;
  DisplayTexture? get _texture => _displays.textures
      .where((t) => t.stream.streamId == widget.streamId)
      .firstOrNull;
  bool get _input =>
      !_closing &&
      !_keyboardChanging &&
      !_annotationMode &&
      _control &&
      _status.acceptsInput &&
      _texture?.stream.ready == true;

  @override
  void initState() {
    super.initState();
    final prefs = ViewPreferences.load(peerId: widget.peerId);
    _fit = prefs.fit == 1 ? ViewFit.original : ViewFit.adaptive;
    _zoomPercent = prefs.zoomPercent;
    _cursorZoomPercent = prefs.cursorZoomPercent;
    _trackpadSpeedPercent = prefs.trackpadSpeedPercent;
    _scrollStyle = prefs.scrollStyle;
    _scrollEdge = prefs.scrollEdge;
    _mouseMapping = MouseMapping(
      reverseWheel: prefs.reverseWheel,
      swapButtons: prefs.swapButtons,
    );
    _keyboardMode = viewerKeyboardModeFromName(prefs.keyboardMode);
    _showMyCursor = prefs.showMyCursor;
    ViewerBridge.setKeyboardTextRejectedHandler(() {
      if (mounted && !_closing) {
        setState(() => _error = tr('文字未发送，请检查控制权限或连接状态'));
      }
    });
    WidgetsBinding.instance.addObserver(this);
    _displays.addListener(_changed);
    _focus.addListener(_onFocusChanged);
    _timer = Timer.periodic(const Duration(milliseconds: 200), (_) => _poll());
    unawaited(_poll());
  }

  void _changed() {
    if (!mounted || _closing) return;
    setState(() {});
    _syncCapture();
  }

  Future<void> _poll() async {
    if (_polling || _closing) return;
    _polling = true;
    try {
      final status = await ViewerBridge.status();
      if (!mounted || _closing) return;
      _watchMediaFailures(_status, status);
      _status = status;
      if (!_fullscreenChanging) _fullscreen = status.fullscreen;
      await _displays.refresh();
      if (!mounted || _closing) return;
      if (!status.isLive ||
          !_displays.state.active ||
          !_displays.state.streams.any((s) => s.streamId == widget.streamId)) {
        await _close();
        return;
      }
      _error = _displays.error;
      _changed();
    } on PlatformException catch (e) {
      if (e.code == 'session_ended') {
        await _close();
      } else if (mounted && !_closing) {
        setState(() => _error = e.message ?? e.code);
      }
    } finally {
      _polling = false;
    }
  }

  Future<void> _quiet(Future<Object?> action) async {
    try {
      await action;
    } on PlatformException {
      /* Session is closing. */
    } on MissingPluginException {
      /* Engine has already detached. */
    }
  }

  Future<void> _toggleFullscreen() async {
    if (_closing || _fullscreenChanging) return;
    setState(() => _fullscreenChanging = true);
    try {
      final value = await ViewerBridge.setFullscreen(!_fullscreen);
      if (mounted && !_closing) setState(() => _fullscreen = value);
    } on PlatformException catch (error) {
      _showMediaFeedback(error.message ?? tr('无法切换全屏'));
    } on MissingPluginException {
      // The native engine may already have detached.
    } finally {
      if (mounted && !_closing) setState(() => _fullscreenChanging = false);
    }
  }

  void _showMediaFeedback(String message) {
    if (!mounted || _closing || message.trim().isEmpty) return;
    ScaffoldMessenger.of(context).showSnackBar(
      SnackBar(content: Text(message), duration: const Duration(seconds: 4)),
    );
  }

  void _watchMediaFailures(ViewerStatus previous, ViewerStatus current) {
    final bool recordingPermissionRevoked = recordingPermissionWasRevoked(
      previous,
      current,
    );
    if (recordingPermissionRevoked) {
      _showMediaFeedback(tr('主机已撤销录制权限，录制已停止'));
    }
    if (current.audioErrors > previous.audioErrors &&
        current.audioError.isNotEmpty) {
      _showMediaFeedback(tr('声音播放失败：{error}', {'error': current.audioError}));
    }
    if (current.microphoneErrors > previous.microphoneErrors &&
        current.microphoneError.isNotEmpty) {
      _showMediaFeedback(
        tr('麦克风发送失败：{error}', {'error': current.microphoneError}),
      );
    }
    if (current.voiceErrors > previous.voiceErrors &&
        current.voiceError.isNotEmpty) {
      _showMediaFeedback(tr('语音通话失败：{error}', {'error': current.voiceError}));
    }
    if (current.recordError.isEmpty) {
      _recordErrorSeen = '';
    } else if (current.recordError != previous.recordError &&
        current.recordError != _recordErrorSeen) {
      _recordErrorSeen = current.recordError;
      if (!recordingPermissionRevoked) {
        _showMediaFeedback(tr('录制失败：{error}', {'error': current.recordError}));
      }
    }
  }

  Future<bool?> _runMediaCommand({
    required bool changing,
    required void Function(bool) setChanging,
    required Future<bool> Function() command,
    required String failure,
  }) async {
    if (_closing || changing) return null;
    setState(() => setChanging(true));
    try {
      return await command();
    } on PlatformException catch (error) {
      _showMediaFeedback(error.message ?? failure);
    } on MissingPluginException {
      // The native viewer is going away.
    } finally {
      if (mounted && !_closing) setState(() => setChanging(false));
    }
    return null;
  }

  Future<void> _toggleAudioMute() async {
    if (!_status.acceptsAudio || _audioChanging) return;
    final bool? applied = await _runMediaCommand(
      changing: _audioChanging,
      setChanging: (value) => _audioChanging = value,
      command: () => ViewerBridge.setAudioMuted(!_status.audioMuted),
      failure: tr('无法切换声音播放'),
    );
    if (applied == false) {
      _showMediaFeedback(tr('当前会话没有可用的音频输出'));
    }
  }

  Future<void> _toggleMicrophone() async {
    final bool enable = !_status.microphoneEnabled;
    if (_microphoneChanging ||
        !_status.isLive ||
        (enable && !_status.acceptsMicrophone)) {
      if (enable && _status.isLive && !_status.acceptsMicrophone) {
        _showMediaFeedback(tr('主机未授权麦克风，无法开启'));
      }
      return;
    }
    final bool? applied = await _runMediaCommand(
      changing: _microphoneChanging,
      setChanging: (value) => _microphoneChanging = value,
      command: () => ViewerBridge.setMicrophone(enable),
      failure: tr('无法切换麦克风'),
    );
    if (enable && applied == false) {
      _showMediaFeedback(tr('主机未授权麦克风，无法开启'));
    }
  }

  Future<void> _toggleVoiceCall() async {
    final bool enable = !_status.voiceEnabled;
    if (_voiceChanging ||
        _status.voicePending ||
        !_status.isLive ||
        (enable && !_status.acceptsVoiceCall)) {
      if (enable && _status.isLive && !_status.acceptsVoiceCall) {
        _showMediaFeedback(tr('主机未授权麦克风，无法开启'));
      }
      return;
    }
    final bool? applied = await _runMediaCommand(
      changing: _voiceChanging,
      setChanging: (value) => _voiceChanging = value,
      command: () => ViewerBridge.setVoiceCall(enable),
      failure: tr('无法切换语音通话'),
    );
    if (enable && applied == false) {
      _showMediaFeedback(tr('主机未授权麦克风，无法开启'));
    }
  }

  Future<void> _toggleRecording() async {
    final bool enable = !_status.recording;
    final bool frameReady = _texture?.stream.ready == true;
    if (_recordingChanging ||
        !((!enable && _status.recording) ||
            (enable && _status.acceptsRecording && frameReady))) {
      if (enable && _status.isLive && !_status.acceptsRecording) {
        _showMediaFeedback(tr('主机未开放录制'));
      }
      return;
    }
    setState(() => _recordingChanging = true);
    String basePath = '';
    try {
      if (enable) basePath = await _prepareRecordingBasePath();
      await ViewerBridge.setRecording(enable, basePath: basePath);
    } on PlatformException catch (error) {
      if (basePath.isNotEmpty) await _discardIntentIfFileMissing(basePath);
      _showMediaFeedback(error.message ?? tr('无法切换本地录制'));
    } on MissingPluginException {
      if (basePath.isNotEmpty) await _discardIntentIfFileMissing(basePath);
      // The native viewer is going away.
    } catch (error) {
      if (basePath.isNotEmpty) await _discardIntentIfFileMissing(basePath);
      _showMediaFeedback(
        tr('录制上传失败：{error}', <String, Object?>{'error': '$error'}),
      );
    } finally {
      if (mounted && !_closing) setState(() => _recordingChanging = false);
    }
  }

  Future<String> _prepareRecordingBasePath() async {
    final RecordingUploadContext? upload = widget.recordingUploadContext;
    if (upload == null) return '';
    final DateTime startedAt = DateTime.now().toUtc();
    final String? profile = Platform.environment['USERPROFILE'];
    final Directory directory = Directory(
      profile == null || profile.isEmpty
          ? Directory.current.path
          : '$profile${Platform.pathSeparator}Videos',
    );
    for (int attempt = 0; attempt < 8; attempt++) {
      final String id = newRecordingUploadJobId();
      final String stamp =
          '${startedAt.year.toString().padLeft(4, '0')}'
          '${startedAt.month.toString().padLeft(2, '0')}'
          '${startedAt.day.toString().padLeft(2, '0')}-'
          '${startedAt.hour.toString().padLeft(2, '0')}'
          '${startedAt.minute.toString().padLeft(2, '0')}'
          '${startedAt.second.toString().padLeft(2, '0')}';
      final String path =
          '${directory.path}${Platform.pathSeparator}chast-$stamp-${id.substring(0, 8)}.mp4';
      if (await File(path).exists()) continue;
      await _recordingUploadQueue.persistIntent(
        RecordingUploadIntent(
          id: id,
          path: path,
          server: upload.server,
          username: upload.username,
          hostId: upload.hostId,
          peerId: upload.peerId,
          startedAtMs: startedAt.millisecondsSinceEpoch,
        ),
      );
      return path;
    }
    throw const FileSystemException('could not reserve a recording file path');
  }

  Future<void> _discardIntentIfFileMissing(String path) async {
    try {
      if (await File(path).exists()) return;
      final RecordingUploadIntent? intent = await _recordingUploadQueue
          .findIntentForPath(path);
      if (intent != null) {
        await _recordingUploadQueue.removeIntent(intent.id);
      }
    } catch (_) {
      // Keep the intent if the queue cannot be safely inspected.
    }
  }

  Future<void> _openAudioOutputMenu(
    BuildContext buttonContext, {
    bool voice = false,
  }) async {
    bool available() => voice ? _status.acceptsVoiceCall : _status.acceptsAudio;
    if (_closing || !available() || _audioMenuChanging) return;
    final List<ViewerAudioOutput> devices;
    try {
      devices = await ViewerBridge.listAudioOutputs();
    } on PlatformException catch (error) {
      _showMediaFeedback(error.message ?? tr('无法列出音频输出设备'));
      return;
    } on MissingPluginException {
      return;
    }
    if (!buttonContext.mounted || _closing || !available()) return;
    final RenderBox? box = buttonContext.findRenderObject() as RenderBox?;
    if (box == null) return;
    final Offset origin = box.localToGlobal(Offset.zero);
    final String? selected = await showMenu<String>(
      context: buttonContext,
      position: RelativeRect.fromLTRB(
        origin.dx,
        origin.dy + box.size.height,
        origin.dx + 300,
        origin.dy + box.size.height,
      ),
      color: const Color(0xFF24252B),
      elevation: 8,
      items: <PopupMenuEntry<String>>[
        _deviceMenuItem(
          id: '',
          title: tr('系统默认输出'),
          detail: tr('跟随 Windows 默认设备'),
          selected: (voice ? _status.voiceDevice : _status.audioDevice).isEmpty,
          icon: Icons.speaker_rounded,
        ),
        for (final ViewerAudioOutput device in devices)
          _deviceMenuItem(
            id: device.id,
            title: device.label,
            detail: device.isDefault ? tr('系统默认设备') : tr('输出设备'),
            selected:
                device.id ==
                (voice ? _status.voiceDevice : _status.audioDevice),
            icon: Icons.volume_up_rounded,
          ),
      ],
    );
    if (selected == null ||
        !mounted ||
        _closing ||
        !available() ||
        _audioMenuChanging ||
        (selected == (voice ? _status.voiceDevice : _status.audioDevice) &&
            (voice ? _status.voicePlaybackEnabled : _status.audioEnabled))) {
      return;
    }
    setState(() => _audioMenuChanging = true);
    try {
      if (!await ViewerBridge.selectAudioOutput(selected)) {
        _showMediaFeedback(tr('当前会话无法切换输出设备'));
      }
    } on PlatformException catch (error) {
      _showMediaFeedback(error.message ?? tr('无法切换音频输出'));
    } on MissingPluginException {
      // The native viewer is going away.
    } finally {
      if (mounted && !_closing) setState(() => _audioMenuChanging = false);
    }
  }

  Future<void> _openMicrophoneMenu(BuildContext buttonContext) async {
    if (_closing || !_status.acceptsMicrophone || _microphoneMenuChanging) {
      return;
    }
    final List<ViewerMicrophoneDevice> devices;
    try {
      devices = await ViewerBridge.listMicrophones();
    } on PlatformException catch (error) {
      _showMediaFeedback(error.message ?? tr('无法列出麦克风设备'));
      return;
    } on MissingPluginException {
      return;
    }
    if (!buttonContext.mounted || _closing || !_status.acceptsMicrophone) {
      return;
    }
    final bool menuAec = _status.audioAec;
    final bool menuNoiseSuppression = _status.audioNoiseSuppression;
    final RenderBox? box = buttonContext.findRenderObject() as RenderBox?;
    if (box == null) return;
    final Offset origin = box.localToGlobal(Offset.zero);
    final Object? selected = await showMenu<Object>(
      context: buttonContext,
      position: RelativeRect.fromLTRB(
        origin.dx,
        origin.dy + box.size.height,
        origin.dx + 300,
        origin.dy + box.size.height,
      ),
      color: const Color(0xFF24252B),
      elevation: 8,
      items: <PopupMenuEntry<Object>>[
        _processingMenuItem(
          _DisplayMicrophoneSetting.aec,
          tr('回声消除'),
          tr('用本机播放的系统声音作参考'),
          _status.audioAec,
        ),
        _processingMenuItem(
          _DisplayMicrophoneSetting.noiseSuppression,
          tr('噪声抑制'),
          tr('抑制平稳底噪，语音优先'),
          _status.audioNoiseSuppression,
        ),
        const PopupMenuDivider(),
        _deviceMenuItem(
          id: '',
          title: tr('系统默认麦克风'),
          detail: tr('跟随默认通信设备'),
          selected: _status.microphoneDevice.isEmpty,
          icon: Icons.settings_voice_rounded,
        ),
        for (final ViewerMicrophoneDevice device in devices)
          _deviceMenuItem(
            id: device.id,
            title: device.label,
            detail: device.isDefault ? tr('系统默认设备') : tr('输入设备'),
            selected: device.id == _status.microphoneDevice,
            icon: Icons.mic_none_rounded,
          ),
      ],
    );
    if (selected == null ||
        !mounted ||
        _closing ||
        !_status.acceptsMicrophone ||
        _microphoneMenuChanging) {
      return;
    }
    setState(() => _microphoneMenuChanging = true);
    try {
      if (selected is _DisplayMicrophoneSetting) {
        final bool? aec = selected == _DisplayMicrophoneSetting.aec
            ? !menuAec
            : null;
        final bool? noiseSuppression =
            selected == _DisplayMicrophoneSetting.noiseSuppression
            ? !menuNoiseSuppression
            : null;
        if (!await ViewerBridge.setAudioProcessing(
          aec: aec,
          noiseSuppression: noiseSuppression,
        )) {
          _showMediaFeedback(tr('当前会话无法修改麦克风处理'));
        }
      } else if (selected is String &&
          selected != _status.microphoneDevice &&
          !await ViewerBridge.selectMicrophone(selected)) {
        _showMediaFeedback(tr('无法切换麦克风'));
      }
    } on PlatformException catch (error) {
      _showMediaFeedback(
        error.message ?? (selected is String ? tr('无法切换麦克风') : tr('无法修改麦克风处理')),
      );
    } on MissingPluginException {
      // The native viewer is going away.
    } finally {
      if (mounted && !_closing) setState(() => _microphoneMenuChanging = false);
    }
  }

  PopupMenuItem<T> _deviceMenuItem<T extends Object>({
    required T id,
    required String title,
    required String detail,
    required bool selected,
    required IconData icon,
  }) => PopupMenuItem<T>(
    value: id,
    height: 46,
    child: Row(
      children: <Widget>[
        Icon(icon, size: 16, color: selected ? kAccentBright : Colors.white54),
        const SizedBox(width: 10),
        Expanded(
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            mainAxisSize: MainAxisSize.min,
            children: <Widget>[
              Text(
                title,
                maxLines: 1,
                overflow: TextOverflow.ellipsis,
                style: TextStyle(
                  fontSize: 12,
                  color: selected ? kAccentBright : Colors.white70,
                ),
              ),
              Text(
                detail,
                maxLines: 1,
                overflow: TextOverflow.ellipsis,
                style: const TextStyle(fontSize: 10, color: Colors.white38),
              ),
            ],
          ),
        ),
        if (selected)
          const Icon(Icons.check_rounded, size: 15, color: kAccentBright),
      ],
    ),
  );

  PopupMenuItem<Object> _processingMenuItem(
    _DisplayMicrophoneSetting setting,
    String title,
    String detail,
    bool enabled,
  ) => PopupMenuItem<Object>(
    value: setting,
    height: 44,
    child: Row(
      children: <Widget>[
        Icon(
          enabled
              ? Icons.check_box_rounded
              : Icons.check_box_outline_blank_rounded,
          size: 16,
          color: enabled ? kAccentBright : Colors.white54,
        ),
        const SizedBox(width: 10),
        Expanded(
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            mainAxisSize: MainAxisSize.min,
            children: <Widget>[
              Text(
                title,
                maxLines: 1,
                overflow: TextOverflow.ellipsis,
                style: TextStyle(
                  fontSize: 12,
                  color: enabled ? kAccentBright : Colors.white70,
                ),
              ),
              Text(
                detail,
                maxLines: 1,
                overflow: TextOverflow.ellipsis,
                style: const TextStyle(fontSize: 10, color: Colors.white38),
              ),
            ],
          ),
        ),
      ],
    ),
  );

  Widget _mediaButton({
    required String tooltip,
    required IconData icon,
    required bool active,
    required bool disabled,
    required bool changing,
    required VoidCallback onPressed,
    void Function(BuildContext context)? onLongPress,
  }) {
    final bool unavailable = disabled || changing || _closing;
    return Tooltip(
      message: tooltip,
      child: SizedBox(
        width: 44,
        height: 48,
        child: Semantics(
          button: true,
          enabled: !unavailable,
          toggled: active,
          label: tooltip,
          child: Material(
            color: Colors.transparent,
            borderRadius: BorderRadius.circular(4),
            child: InkWell(
              borderRadius: BorderRadius.circular(4),
              onTap: unavailable ? null : onPressed,
              onLongPress: unavailable || onLongPress == null
                  ? null
                  : () => onLongPress(context),
              child: Center(
                child: changing
                    ? const SizedBox.square(
                        dimension: 18,
                        child: CircularProgressIndicator(strokeWidth: 2),
                      )
                    : Icon(
                        icon,
                        color: disabled
                            ? Colors.white24
                            : active
                            ? kAccentBright
                            : Colors.grey.shade300,
                      ),
              ),
            ),
          ),
        ),
      ),
    );
  }

  void _release() {
    _contacts.clear();
    _pen = null;
    _buttons = 0;
    _remoteButtons.clear();
    _wheelX = _wheelY = 0;
    unawaited(_quiet(ViewerBridge.releaseInput()));
  }

  void _syncCapture() {
    final lifecycle = WidgetsBinding.instance.lifecycleState;
    final enabled =
        _input &&
        _focus.hasPrimaryFocus &&
        (lifecycle == null || lifecycle == AppLifecycleState.resumed);
    if (_capture == enabled) return;
    _capture = enabled;
    if (!enabled) _release();
    if (!enabled) _nativeKeys = false;
    unawaited(_setCapture(enabled, ++_captureGeneration));
  }

  void _onFocusChanged() {
    if (_focus.hasPrimaryFocus) _reloadPreferences();
    _syncCapture();
  }

  void _reloadPreferences() {
    if (!mounted || _closing) return;
    final prefs = ViewPreferences.load(peerId: widget.peerId);
    if (_showMyCursor && !prefs.showMyCursor) _hideCursorHint();
    setState(() {
      _fit = prefs.fit == 1 ? ViewFit.original : ViewFit.adaptive;
      _zoomPercent = prefs.zoomPercent;
      _cursorZoomPercent = prefs.cursorZoomPercent;
      _trackpadSpeedPercent = prefs.trackpadSpeedPercent;
      _scrollStyle = prefs.scrollStyle;
      _scrollEdge = prefs.scrollEdge;
      _mouseMapping = MouseMapping(
        reverseWheel: prefs.reverseWheel,
        swapButtons: prefs.swapButtons,
      );
      _showMyCursor = prefs.showMyCursor;
    });
    final mode = viewerKeyboardModeFromName(prefs.keyboardMode);
    if (mode != _keyboardMode) {
      unawaited(_changeKeyboardMode(mode, persist: false));
    }
  }

  void _setFit(ViewFit fit) {
    setState(() => _fit = fit);
    ViewPreferences.update(
      peerId: widget.peerId,
      fit: fit == ViewFit.original ? 1 : 0,
    );
  }

  void _setScrollStyle(ViewScrollStyle style, int edge) {
    setState(() {
      _scrollStyle = style;
      _scrollEdge = edge;
    });
    ViewPreferences.update(
      peerId: widget.peerId,
      scrollStyle: style,
      scrollEdge: edge,
    );
  }

  void _setZoomPercent(int percent) {
    setState(() => _zoomPercent = percent);
    ViewPreferences.update(peerId: widget.peerId, zoomPercent: percent);
  }

  void _setCursorZoomPercent(int percent) {
    setState(() => _cursorZoomPercent = percent);
    ViewPreferences.update(peerId: widget.peerId, cursorZoomPercent: percent);
  }

  Future<void> _setCapture(bool enabled, int generation) async {
    var captured = false;
    try {
      if (enabled) await ViewerBridge.setKeyboardMode(_keyboardMode);
      if (!mounted || generation != _captureGeneration) return;
      captured = await ViewerBridge.setKeyCapture(enabled);
    } on PlatformException {
      // The local mode must not silently route text as physical keys.
    } on MissingPluginException {
      // Other embedders may lack native keyboard capture.
    }
    if (!mounted || generation != _captureGeneration) return;
    _nativeKeys = enabled && captured;
    if (enabled && _keyboardMode == ViewerKeyboardMode.local && !captured) {
      if (!_localKeyboardUnavailable) {
        _localKeyboardUnavailable = true;
        ScaffoldMessenger.of(
          context,
        ).showSnackBar(SnackBar(content: Text(tr('本地输入法未启用，请重新聚焦画面或切换物理按键'))));
      }
    } else if (captured || _keyboardMode != ViewerKeyboardMode.local) {
      _localKeyboardUnavailable = false;
    }
  }

  Future<void> _changeKeyboardMode(
    ViewerKeyboardMode mode, {
    bool persist = true,
  }) async {
    if (_keyboardChanging || mode == _keyboardMode) return;
    _keyboardChanging = true;
    _release();
    _syncCapture();
    try {
      await ViewerBridge.setKeyboardMode(mode);
      if (mounted && !_closing) {
        setState(() => _keyboardMode = mode);
        if (persist) {
          ViewPreferences.update(
            peerId: widget.peerId,
            keyboardMode: mode.name,
          );
        }
      }
    } on PlatformException catch (error) {
      if (mounted && !_closing) {
        setState(() => _error = error.message ?? tr('无法切换键盘模式'));
      }
    } finally {
      _keyboardChanging = false;
      if (mounted && !_closing) {
        _focus.requestFocus();
        _syncCapture();
      }
    }
  }

  @override
  void didChangeAppLifecycleState(AppLifecycleState state) {
    if (state != AppLifecycleState.resumed) _release();
    if (state == AppLifecycleState.resumed) _reloadPreferences();
    _syncCapture();
  }

  Future<void> _close() async {
    if (_closing) return;
    setState(() => _closing = true);
    _timer?.cancel();
    _syncCapture();
    _release();
    // The main session keeps running after this window closes, so clear the
    // host-side viewer pointer instead of leaving a stale hint behind.
    _hideCursorHint();
    // Closing this window only finishes its own stroke: the host ink is
    // session-scoped and other windows may still be drawing on it.
    unawaited(_annotation.flush());
    // Native Shutdown also detaches synchronously if the window X destroys
    // this engine before Dart cleanup can finish.
    try {
      await _quiet(_displays.close());
    } finally {
      await _quiet(SessionWindowRequest.close());
    }
  }

  @override
  void dispose() {
    _closing = true;
    _annotationInk.dispose();
    _timer?.cancel();
    ViewerBridge.setKeyboardTextRejectedHandler(null);
    WidgetsBinding.instance.removeObserver(this);
    _displays.removeListener(_changed);
    _focus.removeListener(_onFocusChanged);
    _focus.dispose();
    unawaited(_quiet(ViewerBridge.setKeyCapture(false)));
    _release();
    _hideCursorHint();
    unawaited(_quiet(_displays.close().whenComplete(_displays.dispose)));
    super.dispose();
  }

  int get _modifiers =>
      modifierBitsFor(HardwareKeyboard.instance.physicalKeysPressed) |
      lockBitsFor(HardwareKeyboard.instance.lockModesEnabled);

  KeyEventResult _key(FocusNode node, KeyEvent event) {
    if (!_input || !node.hasPrimaryFocus) return KeyEventResult.ignored;
    if (_nativeKeys || _keyboardMode == ViewerKeyboardMode.local) {
      return KeyEventResult.handled;
    }
    final raw = event.physicalKey.usbHidUsage;
    if ((raw >> 16) != 7 || (raw & 0xffff) == 0) return KeyEventResult.ignored;
    unawaited(
      _quiet(
        ViewerBridge.sendKey(
          usage: raw & 0xffff,
          down: event is! KeyUpEvent,
          physical: true,
          modifiers: _modifiers,
        ),
      ),
    );
    return KeyEventResult.handled;
  }

  void _mouse(int action, {int buttons = 0, int x = 0, int y = 0}) {
    if (!_input) return;
    unawaited(
      _quiet(
        ViewerBridge.sendMouse(
          action: action,
          buttons: buttons,
          x: x,
          y: y,
          modifiers: _modifiers,
        ),
      ),
    );
  }

  (int, int) _point(Offset p) {
    final s = _texture!.stream;
    return frameToDesktop(
      p,
      originX: s.originX,
      originY: s.originY,
      width: s.sourceWidth > 0 ? s.sourceWidth : s.width,
      height: s.sourceHeight > 0 ? s.sourceHeight : s.height,
    );
  }

  void _onCursorHint(Offset frame) {
    if (!_showMyCursor || _texture == null) return;
    final (int x, int y) = _point(frame);
    final int now = DateTime.now().millisecondsSinceEpoch;
    if (_cursorHintOnHost && now - _cursorHintSentMs < _cursorHintIntervalMs) {
      return;
    }
    _cursorHintSentMs = now;
    _cursorHintOnHost = true;
    unawaited(ViewerBridge.showCursor(x: x, y: y, visible: true));
  }

  void _onCursorHintPress(Offset frame) {
    if (!_showMyCursor || _texture == null) return;
    final (int x, int y) = _point(frame);
    _cursorHintSentMs = DateTime.now().millisecondsSinceEpoch;
    _cursorHintOnHost = true;
    unawaited(
      ViewerBridge.showCursor(x: x, y: y, visible: true, pressed: true),
    );
  }

  void _hideCursorHint() {
    if (!_cursorHintOnHost) return;
    _cursorHintOnHost = false;
    unawaited(ViewerBridge.showCursor(x: 0, y: 0, visible: false));
  }

  void _toggleAnnotationMode() {
    final bool enabled = !_annotationMode;
    setState(() => _annotationMode = enabled);
    if (enabled) {
      // _input excludes annotation mode. Release what this window already sent
      // and make _syncCapture disable native capture for the draw-only path.
      _release();
      _syncCapture();
    } else {
      _annotationInk.end();
      unawaited(_annotation.flush());
      _syncCapture();
    }
  }

  void _startAnnotation(Offset frame) {
    if (!_annotationMode || _texture == null) return;
    _annotationInk.begin(0, frame);
    final (int x, int y) = _point(frame);
    unawaited(_annotation.begin(ViewerAnnotationPoint(x, y)));
    setState(() {});
  }

  void _moveAnnotation(Offset frame) {
    if (!_annotationMode || _texture == null || !_annotation.isDrawing) return;
    _annotationInk.move(frame);
    final (int x, int y) = _point(frame);
    unawaited(_annotation.move(ViewerAnnotationPoint(x, y)));
  }

  void _endAnnotation(Offset frame) {
    if (!_annotationMode || _texture == null) return;
    _annotationInk.end();
    final (int x, int y) = _point(frame);
    unawaited(_annotation.end(point: ViewerAnnotationPoint(x, y)));
    setState(() {});
  }

  void _cancelAnnotation() {
    _annotationInk.end();
    unawaited(_annotation.flush());
    if (mounted) setState(() {});
  }

  Future<void> _undoAnnotation() async {
    final bool undone = await _annotation.undo();
    if (undone) _annotationInk.undo();
    if (mounted) setState(() {});
  }

  Future<void> _clearAnnotation() async {
    final bool cleared = await _annotation.clear();
    if (cleared) _annotationInk.clear();
    if (mounted) setState(() {});
  }

  void _move(Offset p, int buttons) {
    if (!_input) return;
    final (x, y) = _point(p);
    var mapped = 0;
    for (var bit = 1; bit <= ViewerMouse.forward; bit <<= 1) {
      if (buttons & bit != 0) {
        mapped |= _remoteButtons[bit] ?? _mouseMapping.buttons(bit);
      }
    }
    _mouse(ViewerMouse.move, buttons: mapped, x: x, y: y);
  }

  void _button(Offset p, int button, bool down) {
    if (!_input) return;
    _move(p, _buttons);
    final mapped = down
        ? _remoteButtons.putIfAbsent(
            button,
            () => _mouseMapping.buttons(button),
          )
        : _remoteButtons.remove(button);
    if (down) {
      _buttons |= button;
    } else {
      _buttons &= ~button;
    }
    if (mapped == null) return;
    _mouse(
      down ? ViewerMouse.buttonDown : ViewerMouse.buttonUp,
      buttons: mapped,
    );
  }

  void _scroll(Offset p, Offset delta) {
    if (!_input) return;
    _move(p, _buttons);
    _wheelX += delta.dx;
    _wheelY += delta.dy;
    final x = (_wheelX / kViewerScrollPixelsPerNotch).truncate().clamp(-10, 10);
    final y = (_wheelY / kViewerScrollPixelsPerNotch).truncate().clamp(-10, 10);
    _wheelX -= x * kViewerScrollPixelsPerNotch;
    _wheelY -= y * kViewerScrollPixelsPerNotch;
    if (x != 0) {
      _mouse(
        ViewerMouse.wheelHorizontal,
        x: _mouseMapping.wheelX(x * kViewerWheelDelta),
      );
    }
    if (y != 0) {
      _mouse(
        ViewerMouse.wheel,
        y: _mouseMapping.wheelY(-y * kViewerWheelDelta),
      );
    }
  }

  void _gesture(Offset p, bool zoom, int x, int y) {
    if (!_input) return;
    _move(p, _buttons);
    unawaited(
      _quiet(
        ViewerBridge.sendGesture(
          zoom: zoom,
          x: zoom ? x : _mouseMapping.wheelX(x),
          y: zoom ? y : _mouseMapping.wheelY(y),
          modifiers: _modifiers,
        ),
      ),
    );
  }

  void _device(PointerEvent event, Offset p) {
    if (!_input) return;
    final (x, y) = _point(p);
    final pressure = windowsPointerPressure(
      event.pressure,
      event.pressureMin,
      event.pressureMax,
    );
    final action = event is PointerDownEvent
        ? ViewerTouchAction.down
        : event is PointerMoveEvent
        ? ViewerTouchAction.move
        : event is PointerCancelEvent
        ? ViewerTouchAction.cancel
        : ViewerTouchAction.up;
    if (event.kind == PointerDeviceKind.touch) {
      final contact = event is PointerDownEvent
          ? _contacts.acquire(event.pointer)
          : event is PointerMoveEvent
          ? _contacts.slotFor(event.pointer)
          : _contacts.release(event.pointer);
      if (contact == null) return;
      unawaited(
        _quiet(
          ViewerBridge.sendTouch(
            action: action,
            contact: contact,
            x: x,
            y: y,
            pressure: pressure,
            modifiers: _modifiers,
          ),
        ),
      );
    } else {
      if (event is PointerDownEvent) _pen = event.pointer;
      if (_pen != event.pointer) return;
      if (event is PointerUpEvent || event is PointerCancelEvent) _pen = null;
      final (tiltX, tiltY) = windowsPenTilt(event.tilt, event.orientation);
      unawaited(
        _quiet(
          ViewerBridge.sendPen(
            action: action,
            x: x,
            y: y,
            pressure: pressure,
            flags: windowsPenFlags(event.kind, event.buttons),
            tiltX: tiltX,
            tiltY: tiltY,
            modifiers: _modifiers,
          ),
        ),
      );
    }
  }

  @override
  Widget build(BuildContext context) {
    final texture = _texture;
    return Scaffold(
      backgroundColor: const Color(0xff101114),
      appBar: AppBar(
        title: Text(
          texture == null
              ? tr('显示器窗口')
              : tr('显示器 {n}', {'n': '${texture.stream.displayIndex + 1}'}),
        ),
        actions: [
          KeyboardModeButton(
            mode: _keyboardMode,
            onChanged: (mode) => unawaited(_changeKeyboardMode(mode)),
          ),
          IconButton(
            tooltip: _control ? tr('关闭远程键鼠') : tr('开启远程键鼠'),
            isSelected: _control,
            icon: const Icon(Icons.mouse_outlined),
            onPressed: !_closing && _status.acceptsInput
                ? () {
                    setState(() => _control = !_control);
                    _focus.requestFocus();
                    _syncCapture();
                  }
                : null,
          ),
          IconButton(
            tooltip: _annotationMode ? tr('退出标注模式') : tr('在主机上标注'),
            isSelected: _annotationMode,
            icon: Icon(
              _annotationMode ? Icons.draw_rounded : Icons.draw_outlined,
            ),
            onPressed: !_closing ? _toggleAnnotationMode : null,
          ),
          IconButton(
            tooltip: tr('撤销上一笔标注'),
            icon: const Icon(Icons.undo_rounded),
            onPressed: !_closing && _annotation.canUndo
                ? () => unawaited(_undoAnnotation())
                : null,
          ),
          IconButton(
            tooltip: tr('清除全部标注'),
            icon: const Icon(Icons.delete_sweep_outlined),
            // Clear is session-wide, so it is available whenever draw mode is
            // on even if this window has not drawn a stroke itself.
            onPressed: !_closing && _annotationMode
                ? () => unawaited(_clearAnnotation())
                : null,
          ),
          ViewScaleControlsButton(
            fit: _fit,
            zoomPercent: _zoomPercent,
            cursorZoomPercent: _cursorZoomPercent,
            scrollStyle: _scrollStyle,
            scrollEdge: _scrollEdge,
            onFitChanged: _setFit,
            onZoomPercentChanged: _setZoomPercent,
            onCursorZoomPercentChanged: _setCursorZoomPercent,
            onScrollChanged: _setScrollStyle,
          ),
          IconButton(
            tooltip: tr(_fullscreen ? '退出全屏' : '全屏'),
            icon: Icon(_fullscreen ? Icons.fullscreen_exit : Icons.fullscreen),
            onPressed: _fullscreenChanging ? null : _toggleFullscreen,
          ),
          IconButton(
            tooltip: tr('关闭窗口'),
            icon: const Icon(Icons.close),
            onPressed: _close,
          ),
        ],
      ),
      body: Column(
        children: [
          if (_error.isNotEmpty)
            Text(_error, style: const TextStyle(color: Colors.orangeAccent)),
          DisplayRecoveryNotice(status: _status),
          Expanded(
            child: Focus(
              focusNode: _focus,
              onKeyEvent: _key,
              autofocus: true,
              child: texture == null || !texture.stream.ready
                  ? Center(
                      child: Text(
                        tr('等待远端画面…'),
                        style: const TextStyle(color: Colors.white70),
                      ),
                    )
                  : ListenableBuilder(
                      listenable: texture,
                      builder: (context, _) {
                        final s = texture.stream;
                        return RemoteView(
                          textureId: texture.textureId,
                          videoWidth: s.width,
                          videoHeight: s.height,
                          sourceWidth: s.sourceWidth,
                          sourceHeight: s.sourceHeight,
                          fit: _fit,
                          zoomPercent: _zoomPercent,
                          trackpadSpeedPercent: _trackpadSpeedPercent,
                          scrollStyle: _scrollStyle,
                          scrollEdge: _scrollEdge,
                          drawEnabled: _annotationMode,
                          captureInput: _input && !_annotationMode,
                          hideCursor:
                              !_annotationMode &&
                              texture.pointer?.visible == true &&
                              texture.cursor != null &&
                              texture.cursorShape == texture.pointer?.shapeId,
                          overlayBuilder: (size) => displayCursorOverlay(
                            texture,
                            size,
                            cursorScale: _cursorZoomPercent / 100.0,
                          ),
                          onFocusRequested: () {
                            _focus.requestFocus();
                            unawaited(_displays.focus(s.streamId));
                          },
                          onHover: _move,
                          onMove: _move,
                          onButton: _button,
                          onScroll: _scroll,
                          onGesture: _gesture,
                          onDevicePointer: _device,
                          onDeviceCancel: _device,
                          onDrawStart: _startAnnotation,
                          onDrawMove: _moveAnnotation,
                          onDrawEnd: _endAnnotation,
                          onDrawCancel: _cancelAnnotation,
                          onCursorHint: _onCursorHint,
                          onCursorHintPress: _onCursorHintPress,
                          onCursorHintExit: _hideCursorHint,
                          ink: _annotationInk,
                        );
                      },
                    ),
            ),
          ),
        ],
      ),
      bottomNavigationBar: BottomAppBar(
        height: 52,
        child: Row(
          mainAxisAlignment: MainAxisAlignment.center,
          children: [
            _mediaButton(
              tooltip: !_status.acceptsAudio
                  ? tr('服务端未启用声音')
                  : _status.audioMuted
                  ? tr('取消静音（长按选择输出设备）')
                  : tr('静音（长按选择输出设备）'),
              icon: _status.audioMuted
                  ? Icons.volume_off_rounded
                  : Icons.volume_up_rounded,
              active:
                  _status.audioEnabled && _status.isLive && !_status.audioMuted,
              disabled: !_status.acceptsAudio,
              changing: _audioChanging || _audioMenuChanging,
              onPressed: () => unawaited(_toggleAudioMute()),
              onLongPress: (context) =>
                  unawaited(_openAudioOutputMenu(context)),
            ),
            _mediaButton(
              tooltip: !_status.acceptsMicrophone && !_status.microphoneEnabled
                  ? tr('服务端未开放麦克风')
                  : _status.microphoneEnabled
                  ? tr('关闭麦克风（长按选择设备）')
                  : tr('开启麦克风（长按选择设备）'),
              icon: _status.microphoneEnabled
                  ? Icons.mic_rounded
                  : Icons.mic_off_rounded,
              active: _status.microphoneEnabled,
              disabled:
                  !_status.isLive ||
                  (!_status.acceptsMicrophone && !_status.microphoneEnabled),
              changing: _microphoneChanging || _microphoneMenuChanging,
              onPressed: () => unawaited(_toggleMicrophone()),
              onLongPress: (context) => unawaited(_openMicrophoneMenu(context)),
            ),
            _mediaButton(
              tooltip: !_status.acceptsVoiceCall && !_status.voiceEnabled
                  ? tr('服务端未开放语音通话')
                  : _status.voicePending
                  ? tr('正在接通主机麦克风…')
                  : _status.voiceEnabled && !_status.voicePlaybackEnabled
                  ? tr('语音输出不可用（点击结束，长按选择设备）')
                  : _status.voiceEnabled
                  ? tr('结束语音通话（长按选择输出设备）')
                  : tr('收听主机麦克风（长按选择输出设备）'),
              icon: _status.voiceEnabled && !_status.voicePlaybackEnabled
                  ? Icons.phone_disabled_rounded
                  : _status.voiceEnabled
                  ? Icons.phone_in_talk_rounded
                  : Icons.phone_outlined,
              active: _status.voiceEnabled && _status.voicePlaybackEnabled,
              disabled:
                  !_status.isLive ||
                  (_status.voicePending) ||
                  (!_status.acceptsVoiceCall && !_status.voiceEnabled),
              changing: _voiceChanging,
              onPressed: () => unawaited(_toggleVoiceCall()),
              onLongPress: (context) =>
                  unawaited(_openAudioOutputMenu(context, voice: true)),
            ),
            _mediaButton(
              tooltip: _status.recording
                  ? tr('停止录制（保存为本地 MP4）')
                  : !_status.acceptsRecording
                  ? (_status.isLive ? tr('主机未开放录制') : tr('会话建立后可录制到本地'))
                  : tr('录制到本地（保存为 MP4）'),
              icon: _status.recording
                  ? Icons.stop_circle_rounded
                  : Icons.fiber_manual_record_rounded,
              active: _status.recording,
              disabled:
                  !_status.recording &&
                  (!_status.acceptsRecording || _texture?.stream.ready != true),
              changing: _recordingChanging,
              onPressed: () => unawaited(_toggleRecording()),
            ),
          ],
        ),
      ),
    );
  }
}
