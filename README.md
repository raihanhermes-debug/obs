# LiveOBSAndroid

A native Android live streaming and recording app prototype.

## What this project includes

- Android app scaffold with a simple UI for camera and screen capture sources.
- `Camera2` YUV capture routed from Java to native C++.
- `AudioRecord` PCM capture pushed from Java to native AAC encoding.
- Native video recording via `AMediaCodec` and MP4 muxing with `AMediaMuxer`.
- Native RTMP publisher with H.264 and AAC packaging.
- VS Code build task for `./gradlew assembleDebug`.

## How to build

### Option 1: Use Gradle wrapper

```bash
chmod +x ./gradlew
./gradlew assembleDebug
```

### Option 2: Use system Gradle

```bash
gradle assembleDebug
```

If `gradlew` is present but missing the wrapper JAR, use an installed Gradle distribution to generate it:

```bash
gradle wrapper
```

## How to run

1. Install the app on an Android device running Android 8.0+.
2. Grant camera, audio, and storage permissions when prompted.
3. Use `Add Webcam Source` or `Add Screen Capture Source`.
4. Start recording to generate an MP4 file under the Movies/LiveOBSAndroid folder.
5. Enter an RTMP URL and stream key, then start streaming.

## Notes

- Camera capture uses `ImageReader` to deliver YUV frames into the native encoder.
- Audio capture uses `AudioRecord` and native AAC encoding for both recording and RTMP streaming.
- The RTMP publisher handles basic handshake, connect, createStream, publish, and audio/video packetization.
- The native engine now routes both video and audio into a single scene encoder pipeline.

## Development

- Editing layout or permissions can be done in `app/src/main/res/layout/activity_main.xml` and `app/src/main/AndroidManifest.xml`.
- Native engine implementation is in `app/src/main/cpp/native-lib.cpp`.
- Java capture and event wiring is in `app/src/main/java/com/example/liveobs/MainActivity.java`.
