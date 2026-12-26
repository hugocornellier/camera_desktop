import 'dart:async';
import 'dart:io';
import 'dart:typed_data';

import 'package:camera/camera.dart';
import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
// material.dart is deprecated from Flutter 3.50 (package:material_ui replaces it).
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:media_kit/media_kit.dart';

import 'capture_shape.dart';
import 'gallery_page.dart';
import 'photo_viewer_page.dart';
import 'recent_media.dart';
import 'video_player_page.dart';

void main() {
  WidgetsFlutterBinding.ensureInitialized();
  MediaKit.ensureInitialized();
  runApp(const CameraExampleApp());
}

class CameraExampleApp extends StatelessWidget {
  const CameraExampleApp({super.key});

  @override
  Widget build(BuildContext context) {
    return MaterialApp(
      title: 'Camera Desktop Example',
      debugShowCheckedModeBanner: false,
      // Workaround for an upstream Flutter Linux freeze (flutter/flutter#153560,
      // still open): the GTK/AT-SPI accessibility bridge blocks the UI thread on
      // a synchronous D-Bus call while walking the semantics tree when an
      // AT-SPI client is active (e.g. on settings changes here). Wrapping the
      // Navigator in ExcludeSemantics prunes the app's accessibility tree,
      // including overlay routes like dropdown popups, which avoids the hang.
      // Trade-off: in-app screen-reader support is disabled. Remove this once
      // the upstream bug is fixed if you need accessibility.
      builder: (context, child) => ExcludeSemantics(child: child!),
      home: const CameraExamplePage(),
    );
  }
}

enum CaptureMode { photo, video }

/// The side of square captures, whatever the camera's resolution.
const int kSquareSize = 480;

const List<({Color value, String label})> kShapeColorOptions = [
  (value: Colors.black, label: 'Black'),
  (value: Colors.white, label: 'White'),
  (value: Colors.red, label: 'Red'),
  (value: Colors.green, label: 'Green'),
  (value: Colors.blue, label: 'Blue'),
];

const List<int> kFpsOptions = [15, 24, 30, 60];

const List<({int value, String label})> kVideoBitrateOptions = [
  (value: 1000000, label: '1 Mbps'),
  (value: 2500000, label: '2.5 Mbps'),
  (value: 5000000, label: '5 Mbps'),
  (value: 10000000, label: '10 Mbps'),
  (value: 20000000, label: '20 Mbps'),
];

const List<({int value, String label})> kAudioBitrateOptions = [
  (value: 64000, label: '64 kbps'),
  (value: 128000, label: '128 kbps'),
  (value: 192000, label: '192 kbps'),
  (value: 256000, label: '256 kbps'),
];

class CameraExamplePage extends StatefulWidget {
  const CameraExamplePage({super.key});

  @override
  State<CameraExamplePage> createState() => _CameraExamplePageState();
}

class _CameraExamplePageState extends State<CameraExamplePage> {
  CameraController? _controller;
  List<CameraDescription> _cameras = [];
  String? _errorMessage;
  bool _isInitialized = false;
  bool _isCapturing = false;

  CaptureMode _mode = CaptureMode.photo;
  bool _isRecording = false;
  bool _isStoppingRecording = false;
  Duration _recordingDuration = Duration.zero;
  Timer? _recordingTimer;
  int _nextPendingVideoId = 1;
  final List<_PendingVideo> _pendingVideos = <_PendingVideo>[];

  // Settings state, these drive the CameraController constructor.
  int _selectedCameraIndex = 0;
  ResolutionPreset _resolutionPreset = ResolutionPreset.veryHigh;
  int _fps = 30;
  int _videoBitrate = 5000000;
  int _audioBitrate = 128000;
  bool _enableAudio = true;
  CaptureShape _shape = CaptureShape.off;
  Color _shapeColor = Colors.black;
  Uint8List? _overlay;
  // The microphones the settings list, and the one to record with (null for
  // the system's default).
  List<CameraDesktopMicrophone> _microphones = [];
  CameraDesktopMicrophone? _microphone;
  bool _showSettings = false;
  bool _isReinitializing = false;

  StreamSubscription<CameraErrorEvent>? _cameraErrors;

  final RecentMediaStore _mediaStore = RecentMediaStore();

  @override
  void initState() {
    super.initState();
    _initCamera();
  }

  Future<void> _initCamera() async {
    try {
      _cameras = await availableCameras();
      if (_cameras.isEmpty) {
        setState(() => _errorMessage = 'No cameras found');
        return;
      }
      await _createAndInitController();
    } on CameraException catch (e) {
      setState(() => _errorMessage = 'Camera error: ${e.description}');
    } catch (e) {
      setState(() => _errorMessage = 'Error: $e');
    }
  }

  /// Lists the microphones again, for those plugged in or out meanwhile.
  Future<void> _loadMicrophones() async {
    final platform = CameraPlatform.instance;
    if (platform is! CameraDesktopPlugin) return;
    try {
      final microphones = await platform.availableMicrophones();
      if (mounted) setState(() => _microphones = microphones);
    } on CameraException catch (e) {
      _showMessage('Listing microphones failed: ${e.description}');
    }
  }

  void _showMessage(String message) {
    if (!mounted) return;
    ScaffoldMessenger.of(
      context,
    ).showSnackBar(SnackBar(content: Text(message)));
  }

  Future<void> _createAndInitController() async {
    _overlay = await _shape.overlay(kSquareSize, _shapeColor);
    final camera = _cameras[_selectedCameraIndex];
    final platform = CameraPlatform.instance;
    if (platform is CameraDesktopPlugin) {
      // Read when the camera is initialized.
      platform.setCameraSettings(
        camera,
        CameraDesktopSettings(
          squareSize: _shape == CaptureShape.off ? null : kSquareSize,
          squareOverlay: _overlay,
          microphoneId: _microphone?.id,
        ),
      );
    }
    final controller = CameraController(
      camera,
      _resolutionPreset,
      enableAudio: _enableAudio,
      fps: _fps,
      videoBitrate: _videoBitrate,
      audioBitrate: _audioBitrate,
    );

    await controller.initialize();
    if (!mounted) return;

    // For example when the chosen microphone is unplugged while it records.
    _cameraErrors = platform
        .onCameraError(controller.cameraId)
        .listen((e) => _showMessage('Camera error: ${e.description}'));

    setState(() {
      _controller = controller;
      _isInitialized = true;
      _isReinitializing = false;
      _errorMessage = null;
    });
  }

  Future<void> _reinitCamera() async {
    if (_isRecording || _isStoppingRecording) return;

    setState(() {
      _isReinitializing = true;
      _isInitialized = false;
    });

    await _cameraErrors?.cancel();
    await _controller?.dispose();
    _controller = null;

    try {
      await _createAndInitController();
    } on CameraException catch (e) {
      if (!mounted) return;
      setState(() {
        _isReinitializing = false;
        _errorMessage = 'Camera error: ${e.description}';
      });
    } catch (e) {
      if (!mounted) return;
      setState(() {
        _isReinitializing = false;
        _errorMessage = 'Error: $e';
      });
    }
  }

  Future<void> _takePicture() async {
    if (_controller == null || !_isInitialized || _isCapturing) return;
    setState(() => _isCapturing = true);
    try {
      final file = await _controller!.takePicture();
      if (!mounted) return;
      _mediaStore.add(file.path, MediaType.photo);
      setState(() => _errorMessage = null);
    } on CameraException catch (e) {
      if (!mounted) return;
      ScaffoldMessenger.of(context).showSnackBar(
        SnackBar(content: Text('Capture failed: ${e.description}')),
      );
    } finally {
      if (mounted) setState(() => _isCapturing = false);
    }
  }

  Future<void> _startRecording() async {
    if (_controller == null || !_isInitialized || _isRecording) return;
    try {
      await _controller!.startVideoRecording();
      if (!mounted) return;
      setState(() {
        _isRecording = true;
        _recordingDuration = Duration.zero;
      });
      _recordingTimer = Timer.periodic(const Duration(seconds: 1), (_) {
        if (mounted) {
          setState(() => _recordingDuration += const Duration(seconds: 1));
        }
      });
    } on CameraException catch (e) {
      if (!mounted) return;
      ScaffoldMessenger.of(context).showSnackBar(
        SnackBar(content: Text('Recording failed: ${e.description}')),
      );
    }
  }

  Future<void> _stopRecording() async {
    if (!_isRecording || _isStoppingRecording || _controller == null) return;
    _recordingTimer?.cancel();
    final pendingId = _nextPendingVideoId++;
    setState(() {
      _isRecording = false;
      _isStoppingRecording = true;
      _pendingVideos.insert(0, _PendingVideo(id: pendingId));
    });

    unawaited(_finalizeVideoStop(pendingId));
  }

  Future<void> _finalizeVideoStop(int pendingId) async {
    try {
      final file = await _controller!.stopVideoRecording();
      if (!mounted) return;
      _mediaStore.add(file.path, MediaType.video);
      setState(() {
        _isStoppingRecording = false;
        _pendingVideos.removeWhere((p) => p.id == pendingId);
      });
    } on CameraException catch (e) {
      if (!mounted) return;
      setState(() {
        _isStoppingRecording = false;
        _pendingVideos.removeWhere((p) => p.id == pendingId);
      });
      ScaffoldMessenger.of(context).showSnackBar(
        SnackBar(content: Text('Stop recording failed: ${e.description}')),
      );
    } catch (e) {
      if (!mounted) return;
      setState(() {
        _isStoppingRecording = false;
        _pendingVideos.removeWhere((p) => p.id == pendingId);
      });
      ScaffoldMessenger.of(
        context,
      ).showSnackBar(SnackBar(content: Text('Stop recording failed: $e')));
    }
  }

  String _formatTimer(Duration d) {
    final minutes = d.inMinutes.remainder(60).toString().padLeft(2, '0');
    final seconds = d.inSeconds.remainder(60).toString().padLeft(2, '0');
    return '$minutes:$seconds';
  }

  @override
  void dispose() {
    _recordingTimer?.cancel();
    _cameraErrors?.cancel();
    _controller?.dispose();
    _mediaStore.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(
        title: const Text('Camera Desktop Example'),
        actions: [
          IconButton(
            icon: Icon(
              _showSettings ? Icons.settings : Icons.settings_outlined,
            ),
            tooltip: 'Settings',
            onPressed: _isRecording
                ? null
                : () {
                    setState(() => _showSettings = !_showSettings);
                    if (_showSettings) _loadMicrophones();
                  },
          ),
          IconButton(
            icon: Badge(
              label: Text('${_mediaStore.count + _pendingVideos.length}'),
              isLabelVisible:
                  _mediaStore.isNotEmpty || _pendingVideos.isNotEmpty,
              child: const Icon(Icons.photo_library),
            ),
            tooltip:
                'Gallery (${_mediaStore.count + _pendingVideos.length}/${RecentMediaStore.maxItems})',
            onPressed: () => Navigator.push(
              context,
              MaterialPageRoute(
                builder: (_) => GalleryPage(items: _mediaStore.items),
              ),
            ),
          ),
        ],
      ),
      body: Row(
        children: [
          Expanded(
            child: Column(
              children: [
                Expanded(child: _buildPreview()),
                if (_isInitialized) _buildControlBar(),
                if (_mediaStore.isNotEmpty || _pendingVideos.isNotEmpty)
                  _buildThumbnailStrip(),
              ],
            ),
          ),
          // Also after an error, to choose something else.
          if (_showSettings && _cameras.isNotEmpty) _buildSettingsPanel(),
        ],
      ),
    );
  }

  Widget _buildPreview() {
    if (_errorMessage != null && !_isInitialized && !_isReinitializing) {
      return Center(child: Text(_errorMessage!));
    }
    if (!_isInitialized || _controller == null) {
      return const Center(child: CircularProgressIndicator());
    }
    return Stack(
      children: [
        Center(
          child: _shape == CaptureShape.off
              ? CameraPreview(_controller!)
              : _SquarePreview(_controller!, _overlay),
        ),
        if (_isRecording)
          Positioned(
            top: 16,
            left: 0,
            right: 0,
            child: Center(
              child: Container(
                padding: const EdgeInsets.symmetric(
                  horizontal: 12,
                  vertical: 6,
                ),
                decoration: BoxDecoration(
                  color: Colors.black54,
                  borderRadius: BorderRadius.circular(16),
                ),
                child: Row(
                  mainAxisSize: MainAxisSize.min,
                  children: [
                    const Icon(
                      Icons.fiber_manual_record,
                      color: Colors.red,
                      size: 14,
                    ),
                    const SizedBox(width: 6),
                    Text(
                      'REC ${_formatTimer(_recordingDuration)}',
                      style: const TextStyle(
                        color: Colors.white,
                        fontSize: 14,
                        fontWeight: FontWeight.w600,
                      ),
                    ),
                  ],
                ),
              ),
            ),
          ),
      ],
    );
  }

  String _resolutionLabel(ResolutionPreset preset) {
    return switch (preset) {
      ResolutionPreset.low => 'Low (240p)',
      ResolutionPreset.medium => 'Medium (480p)',
      ResolutionPreset.high => 'High (720p)',
      ResolutionPreset.veryHigh => 'Very High (1080p)',
      ResolutionPreset.ultraHigh => 'Ultra High (4K)',
      ResolutionPreset.max => 'Max',
    };
  }

  /// Settings recreate the camera, so they wait for what it is doing.
  bool get _settingsLocked =>
      _isReinitializing || _isRecording || _isStoppingRecording;

  void _changeSetting(VoidCallback change) {
    setState(change);
    _reinitCamera();
  }

  Widget _buildSettingsPanel() {
    final colors = Theme.of(context).colorScheme;
    return Container(
      width: 320,
      decoration: BoxDecoration(
        color: colors.surfaceContainerLow,
        border: Border(left: BorderSide(color: colors.outlineVariant)),
      ),
      child: ListView(
        padding: const EdgeInsets.fromLTRB(16, 4, 16, 16),
        children: [
          _buildSectionTitle('Camera'),
          if (_cameras.length > 1)
            _buildDropdownSetting<int>(
              label: 'Device',
              value: _selectedCameraIndex,
              options: {
                for (final (i, camera) in _cameras.indexed)
                  // Without the device ID at the end.
                  i: camera.name.replaceFirst(RegExp(r' \([^()]*\)$'), ''),
              },
              onChanged: (v) => _selectedCameraIndex = v,
            ),
          _buildDropdownSetting<ResolutionPreset>(
            label: 'Resolution',
            value: _resolutionPreset,
            options: {
              for (final p in ResolutionPreset.values) p: _resolutionLabel(p),
            },
            onChanged: (v) => _resolutionPreset = v,
          ),
          _buildDropdownSetting<int>(
            label: 'Frame rate',
            value: _fps,
            options: {for (final f in kFpsOptions) f: '$f fps'},
            onChanged: (v) => _fps = v,
          ),
          _buildSectionTitle('Recording'),
          _buildDropdownSetting<int>(
            label: 'Video bitrate',
            value: _videoBitrate,
            options: {for (final o in kVideoBitrateOptions) o.value: o.label},
            onChanged: (v) => _videoBitrate = v,
          ),
          _buildSetting(
            label: 'Audio',
            child: Align(
              alignment: Alignment.centerRight,
              child: Switch(
                value: _enableAudio,
                onChanged: _settingsLocked
                    ? null
                    : (v) => _changeSetting(() => _enableAudio = v),
              ),
            ),
          ),
          if (_enableAudio) ...[
            _buildDropdownSetting<String?>(
              label: 'Microphone',
              value: _microphone?.id,
              options: {
                null: 'System default',
                for (final m in _microphones)
                  m.id: m.isDefault ? '${m.name} (default)' : m.name,
                if (_microphone case final chosen?
                    when !_microphones.any((m) => m.id == chosen.id))
                  chosen.id: '${chosen.name} (not connected)',
              },
              onChanged: (id) => _microphone = id == null
                  ? null
                  : _microphones.firstWhere((m) => m.id == id),
            ),
            _buildDropdownSetting<int>(
              label: 'Audio bitrate',
              value: _audioBitrate,
              options: {for (final o in kAudioBitrateOptions) o.value: o.label},
              onChanged: (v) => _audioBitrate = v,
            ),
          ],
          _buildSectionTitle('Shape'),
          _buildShapeSetting(),
          if (_shape.hasOverlay)
            _buildSetting(label: 'Color', child: _buildColorDots()),
          if (_shape != CaptureShape.off)
            Padding(
              padding: const EdgeInsets.only(top: 8),
              child: Text(
                'Photos and videos are saved as '
                '$kSquareSize\u00d7$kSquareSize, with the shape in the file.',
                style: Theme.of(
                  context,
                ).textTheme.bodySmall?.copyWith(color: colors.onSurfaceVariant),
              ),
            ),
        ],
      ),
    );
  }

  Widget _buildSectionTitle(String title) {
    final theme = Theme.of(context);
    return Padding(
      padding: const EdgeInsets.only(top: 16, bottom: 4),
      child: Text(
        title,
        style: theme.textTheme.titleSmall?.copyWith(
          color: theme.colorScheme.primary,
        ),
      ),
    );
  }

  Widget _buildSetting({required String label, required Widget child}) {
    return SizedBox(
      height: 44,
      child: Row(
        children: [
          SizedBox(width: 96, child: Text(label)),
          Expanded(child: child),
        ],
      ),
    );
  }

  Widget _buildDropdownSetting<T>({
    required String label,
    required T value,
    required Map<T, String> options,
    required ValueChanged<T> onChanged,
  }) {
    final theme = Theme.of(context);
    return _buildSetting(
      label: label,
      child: Container(
        height: 36,
        padding: const EdgeInsets.only(left: 12, right: 4),
        decoration: BoxDecoration(
          color: theme.colorScheme.surfaceContainerHighest,
          borderRadius: BorderRadius.circular(8),
        ),
        child: DropdownButton<T>(
          value: value,
          isExpanded: true,
          underline: const SizedBox.shrink(),
          borderRadius: BorderRadius.circular(8),
          style: theme.textTheme.bodyMedium,
          items: [
            for (final MapEntry(:key, value: text) in options.entries)
              DropdownMenuItem(
                value: key,
                child: Text(text, overflow: TextOverflow.ellipsis),
              ),
          ],
          onChanged: _settingsLocked
              ? null
              : (v) {
                  if (v == value) return;
                  // Null is a choice when T is nullable.
                  _changeSetting(() => onChanged(v as T));
                },
        ),
      ),
    );
  }

  Widget _buildShapeSetting() {
    return Padding(
      padding: const EdgeInsets.symmetric(vertical: 4),
      child: SegmentedButton<CaptureShape>(
        showSelectedIcon: false,
        segments: [
          for (final shape in CaptureShape.values)
            ButtonSegment(
              value: shape,
              icon: Icon(switch (shape) {
                CaptureShape.off => Icons.block,
                CaptureShape.square => Icons.crop_square,
                CaptureShape.circle => Icons.circle_outlined,
                CaptureShape.star => Icons.star_border,
              }),
              tooltip: shape.label,
            ),
        ],
        selected: {_shape},
        onSelectionChanged: _settingsLocked
            ? null
            : (v) => _changeSetting(() => _shape = v.first),
      ),
    );
  }

  Widget _buildColorDots() {
    final colors = Theme.of(context).colorScheme;
    return Row(
      mainAxisAlignment: MainAxisAlignment.spaceBetween,
      children: [
        for (final o in kShapeColorOptions)
          Tooltip(
            message: o.label,
            child: InkWell(
              customBorder: const CircleBorder(),
              onTap: _settingsLocked || o.value == _shapeColor
                  ? null
                  : () => _changeSetting(() => _shapeColor = o.value),
              child: Container(
                width: 32,
                height: 32,
                padding: const EdgeInsets.all(3),
                decoration: BoxDecoration(
                  shape: BoxShape.circle,
                  border: Border.all(
                    width: 2,
                    color: o.value == _shapeColor
                        ? colors.primary
                        : Colors.transparent,
                  ),
                ),
                child: DecoratedBox(
                  decoration: BoxDecoration(
                    color: o.value,
                    shape: BoxShape.circle,
                    border: Border.all(color: colors.outlineVariant),
                  ),
                ),
              ),
            ),
          ),
      ],
    );
  }

  Widget _buildControlBar() {
    return Container(
      padding: const EdgeInsets.symmetric(vertical: 12, horizontal: 16),
      child: FittedBox(
        fit: BoxFit.scaleDown,
        child: Row(
          children: [
            SegmentedButton<CaptureMode>(
              segments: const [
                ButtonSegment(
                  value: CaptureMode.photo,
                  icon: Icon(Icons.camera_alt),
                ),
                ButtonSegment(
                  value: CaptureMode.video,
                  icon: Icon(Icons.videocam),
                ),
              ],
              selected: {_mode},
              onSelectionChanged: _isRecording
                  ? null
                  : (selection) => setState(() => _mode = selection.first),
            ),
            const SizedBox(width: 24),
            _buildCaptureButton(),
          ],
        ),
      ),
    );
  }

  Widget _buildCaptureButton() {
    if (_mode == CaptureMode.photo) {
      return FloatingActionButton(
        onPressed: _isCapturing ? null : _takePicture,
        backgroundColor: Colors.white,
        foregroundColor: Colors.black87,
        child: _isCapturing
            ? const SizedBox(
                width: 24,
                height: 24,
                child: CircularProgressIndicator(strokeWidth: 2),
              )
            : const Icon(Icons.camera_alt),
      );
    }

    // Video mode
    if (_isRecording) {
      return FloatingActionButton(
        onPressed: _stopRecording,
        backgroundColor: Colors.red,
        foregroundColor: Colors.white,
        child: const Icon(Icons.stop),
      );
    }

    return FloatingActionButton(
      onPressed: _isStoppingRecording ? null : _startRecording,
      backgroundColor: Colors.red,
      foregroundColor: Colors.white,
      child: _isStoppingRecording
          ? const SizedBox(
              width: 24,
              height: 24,
              child: CircularProgressIndicator(
                strokeWidth: 2,
                color: Colors.white,
              ),
            )
          : const Icon(Icons.fiber_manual_record),
    );
  }

  Widget _buildThumbnailStrip() {
    final items = _mediaStore.items;
    final pendingCount = _pendingVideos.length;
    return SizedBox(
      height: 72,
      child: ListView.builder(
        scrollDirection: Axis.horizontal,
        padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 4),
        itemCount: pendingCount + items.length,
        itemBuilder: (context, index) {
          final isPending = index < pendingCount;
          final item = isPending ? null : items[index - pendingCount];
          return Padding(
            padding: const EdgeInsets.symmetric(horizontal: 4),
            child: GestureDetector(
              onTap: () {
                if (isPending) {
                  ScaffoldMessenger.of(context).showSnackBar(
                    const SnackBar(
                      content: Text('Video is still processing. Please wait.'),
                    ),
                  );
                } else {
                  _onThumbnailTap(item!, index - pendingCount);
                }
              },
              child: ClipRRect(
                borderRadius: BorderRadius.circular(8),
                child: SizedBox(
                  width: 64,
                  height: 64,
                  child: isPending
                      ? _buildPendingVideoThumbnail()
                      : item!.isVideo
                      ? _buildVideoThumbnail()
                      : _buildPhotoThumbnail(item),
                ),
              ),
            ),
          );
        },
      ),
    );
  }

  void _onThumbnailTap(MediaEntry item, int index) {
    if (item.isVideo) {
      Navigator.push(
        context,
        MaterialPageRoute(builder: (_) => VideoPlayerPage(path: item.path)),
      );
    } else {
      final photoItems = _mediaStore.items.where((e) => e.isPhoto).toList();
      final photoIndex = photoItems.indexOf(item);
      Navigator.push(
        context,
        MaterialPageRoute(
          builder: (_) => PhotoViewerPage(
            items: photoItems,
            initialIndex: photoIndex >= 0 ? photoIndex : 0,
          ),
        ),
      );
    }
  }

  Widget _buildVideoThumbnail() {
    return Container(
      color: Colors.grey.shade800,
      child: const Center(
        child: Icon(Icons.play_circle_fill, size: 28, color: Colors.white70),
      ),
    );
  }

  Widget _buildPendingVideoThumbnail() {
    return Stack(
      fit: StackFit.expand,
      children: [
        Container(color: Colors.grey.shade700),
        const Center(
          child: SizedBox(
            width: 22,
            height: 22,
            child: CircularProgressIndicator(
              strokeWidth: 2,
              color: Colors.white,
            ),
          ),
        ),
        Align(
          alignment: Alignment.bottomCenter,
          child: Container(
            color: Colors.black54,
            width: double.infinity,
            padding: const EdgeInsets.symmetric(vertical: 2),
            child: const Text(
              'Processing',
              textAlign: TextAlign.center,
              style: TextStyle(color: Colors.white, fontSize: 9),
            ),
          ),
        ),
      ],
    );
  }

  Widget _buildPhotoThumbnail(MediaEntry item) {
    return Image.file(
      File(item.path),
      width: 64,
      height: 64,
      fit: BoxFit.cover,
      cacheWidth: 120,
      errorBuilder: (_, error, stackTrace) => Container(
        width: 64,
        height: 64,
        color: Colors.grey.shade300,
        child: const Icon(Icons.broken_image, size: 20),
      ),
    );
  }
}

/// The center square of the preview under [overlay]: what is captured.
class _SquarePreview extends StatelessWidget {
  const _SquarePreview(this.controller, this.overlay);

  final CameraController controller;
  final Uint8List? overlay;

  @override
  Widget build(BuildContext context) {
    return AspectRatio(
      aspectRatio: 1,
      child: Stack(
        fit: StackFit.expand,
        children: [
          FittedBox(
            fit: BoxFit.cover,
            clipBehavior: Clip.hardEdge,
            child: SizedBox.fromSize(
              size: controller.value.previewSize,
              child: controller.buildPreview(),
            ),
          ),
          if (overlay case final overlay?)
            Image.memory(overlay, fit: BoxFit.fill),
        ],
      ),
    );
  }
}

class _PendingVideo {
  final int id;

  _PendingVideo({required this.id});
}
