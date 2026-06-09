package com.example.liveobs;

import android.Manifest;
import android.app.Activity;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.ImageFormat;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.Image;
import android.media.ImageReader;
import android.media.AudioFormat;
import android.media.AudioRecord;
import android.media.MediaRecorder;
import android.hardware.display.DisplayManager;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.util.Size;
import android.media.projection.MediaProjection;
import android.media.projection.MediaProjectionManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.HandlerThread;
import android.widget.Button;
import android.widget.EditText;
import android.widget.TextView;
import androidx.annotation.NonNull;
import androidx.appcompat.app.AppCompatActivity;
import androidx.core.app.ActivityCompat;
import androidx.core.content.ContextCompat;
import java.io.File;
import java.nio.ByteBuffer;

public class MainActivity extends AppCompatActivity {
    private static final int REQUEST_PERMISSIONS = 110;
    private static final int REQUEST_MEDIA_PROJECTION = 111;
    private static final String[] REQUIRED_PERMISSIONS = new String[]{
            Manifest.permission.CAMERA,
            Manifest.permission.RECORD_AUDIO,
            Manifest.permission.WRITE_EXTERNAL_STORAGE
    };

    private MediaProjectionManager projectionManager;
    private MediaProjection mediaProjection;
    private VirtualDisplay virtualDisplay;
    private ImageReader imageReader;
    private HandlerThread imageReaderThread;
    private Handler imageReaderHandler;
    private AudioRecord audioRecord;
    private Thread audioThread;
    private boolean audioCapturing = false;
    private int audioSampleRate = 44100;
    private int audioChannelCount = 1;

    private CameraDevice cameraDevice;
    private CameraCaptureSession cameraCaptureSession;
    private ImageReader cameraImageReader;

    private TextView statusText;
    private Button recordButton;
    private Button streamButton;
    private boolean isRecording = false;
    private boolean isStreaming = false;
    private SceneManager sceneManager;
    private EditText streamUrlInput;
    private EditText streamKeyInput;

    private final int captureWidth = 1280;
    private final int captureHeight = 720;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_main);

        statusText = findViewById(R.id.statusText);
        recordButton = findViewById(R.id.recordButton);
        streamButton = findViewById(R.id.streamButton);
        streamUrlInput = findViewById(R.id.streamUrlInput);
        streamKeyInput = findViewById(R.id.streamKeyInput);

        sceneManager = new SceneManager();
        sceneManager.initEngine(captureWidth, captureHeight);

        projectionManager = (MediaProjectionManager) getSystemService(Context.MEDIA_PROJECTION_SERVICE);

        findViewById(R.id.cameraButton).setOnClickListener(v -> addCameraSource());
        findViewById(R.id.screenButton).setOnClickListener(v -> requestScreenCapture());
        findViewById(R.id.recordButton).setOnClickListener(v -> toggleRecording());
        findViewById(R.id.streamButton).setOnClickListener(v -> toggleStreaming());

        ensurePermissions();
        createNotificationChannel();
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        stopScreenCapture();
        if (imageReaderThread != null) {
            imageReaderThread.quitSafely();
        }
    }

    private void ensurePermissions() {
        boolean granted = true;
        for (String permission : REQUIRED_PERMISSIONS) {
            if (ContextCompat.checkSelfPermission(this, permission) != PackageManager.PERMISSION_GRANTED) {
                granted = false;
                break;
            }
        }
        if (!granted) {
            ActivityCompat.requestPermissions(this, REQUIRED_PERMISSIONS, REQUEST_PERMISSIONS);
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, @NonNull String[] permissions, @NonNull int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQUEST_PERMISSIONS) {
            for (int result : grantResults) {
                if (result != PackageManager.PERMISSION_GRANTED) {
                    statusText.setText("Permissions required to capture and stream.");
                    return;
                }
            }
            statusText.setText("Ready to build scenes.");
        }
    }

    private void addCameraSource() {
        sceneManager.addCameraSource();
        startCameraCapture();
        statusText.setText("Camera source added to the scene.");
    }

    private void requestScreenCapture() {
        if (projectionManager == null) {
            statusText.setText("Screen projection manager unavailable.");
            return;
        }
        startActivityForResult(projectionManager.createScreenCaptureIntent(), REQUEST_MEDIA_PROJECTION);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQUEST_MEDIA_PROJECTION && resultCode == Activity.RESULT_OK) {
            mediaProjection = projectionManager.getMediaProjection(resultCode, data);
            sceneManager.addScreenSource();
            startScreenCapture();
            statusText.setText("Screen capture source added to the scene.");
        }
    }

    private void ensureCaptureThread() {
        if (imageReaderThread == null) {
            imageReaderThread = new HandlerThread("CaptureThread");
            imageReaderThread.start();
            imageReaderHandler = new Handler(imageReaderThread.getLooper());
        }
    }

    private void startScreenCapture() {
        stopScreenCapture();
        ensureCaptureThread();

        imageReader = ImageReader.newInstance(captureWidth, captureHeight, ImageFormat.YUV_420_888, 2);
        imageReader.setOnImageAvailableListener(reader -> {
            Image image = null;
            try {
                image = reader.acquireLatestImage();
                if (image != null) {
                    processImage(image);
                }
            } finally {
                if (image != null) {
                    image.close();
                }
            }
        }, imageReaderHandler);

        virtualDisplay = mediaProjection.createVirtualDisplay(
                "LiveOBSAndroidScreen",
                captureWidth,
                captureHeight,
                getResources().getDisplayMetrics().densityDpi,
                DisplayManager.VIRTUAL_DISPLAY_FLAG_PUBLIC,
                imageReader.getSurface(),
                null,
                null);

        sceneManager.setCaptureResolution(captureWidth, captureHeight);
    }

    private void startCameraCapture() {
        ensureCaptureThread();
        CameraManager manager = (CameraManager) getSystemService(Context.CAMERA_SERVICE);
        try {
            String[] cameraIds = manager.getCameraIdList();
            if (cameraIds.length == 0) return;
            String cameraId = cameraIds[0];
            CameraCharacteristics characteristics = manager.getCameraCharacteristics(cameraId);
            StreamConfigurationMap map = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            Size[] sizes = map.getOutputSizes(ImageFormat.YUV_420_888);
            Size chosen = sizes.length > 0 ? sizes[0] : new Size(captureWidth, captureHeight);

            cameraImageReader = ImageReader.newInstance(chosen.getWidth(), chosen.getHeight(), ImageFormat.YUV_420_888, 2);
            cameraImageReader.setOnImageAvailableListener(reader -> {
                Image image = null;
                try {
                    image = reader.acquireLatestImage();
                    if (image != null) processImage(image);
                } finally {
                    if (image != null) image.close();
                }
            }, imageReaderHandler);

            sceneManager.setCaptureResolution(chosen.getWidth(), chosen.getHeight());

            manager.openCamera(cameraId, new CameraDevice.StateCallback() {
                @Override
                public void onOpened(@NonNull CameraDevice camera) {
                    cameraDevice = camera;
                    try {
                        CaptureRequest.Builder builder = cameraDevice.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
                        builder.addTarget(cameraImageReader.getSurface());
                        cameraDevice.createCaptureSession(java.util.Collections.singletonList(cameraImageReader.getSurface()), new CameraCaptureSession.StateCallback() {
                            @Override
                            public void onConfigured(@NonNull CameraCaptureSession session) {
                                cameraCaptureSession = session;
                                try {
                                    session.setRepeatingRequest(builder.build(), null, imageReaderHandler);
                                } catch (CameraAccessException e) {
                                    e.printStackTrace();
                                }
                            }

                            @Override
                            public void onConfigureFailed(@NonNull CameraCaptureSession session) {
                            }
                        }, imageReaderHandler);
                    } catch (CameraAccessException e) {
                        e.printStackTrace();
                    }
            }

                @Override
                public void onDisconnected(@NonNull CameraDevice camera) {
                    camera.close();
                    cameraDevice = null;
                }

                @Override
                public void onError(@NonNull CameraDevice camera, int error) {
                    camera.close();
                    cameraDevice = null;
                }
            }, imageReaderHandler);
        } catch (CameraAccessException ex) {
            ex.printStackTrace();
        }
    }

    private void stopCameraCapture() {
        if (cameraCaptureSession != null) {
            try { cameraCaptureSession.close(); } catch (Exception ignored) {}
            cameraCaptureSession = null;
        }
        if (cameraDevice != null) {
            try { cameraDevice.close(); } catch (Exception ignored) {}
            cameraDevice = null;
        }
        if (cameraImageReader != null) {
            try { cameraImageReader.close(); } catch (Exception ignored) {}
            cameraImageReader = null;
        }
    }

    private void stopScreenCapture() {
        if (virtualDisplay != null) {
            virtualDisplay.release();
            virtualDisplay = null;
        }
        if (imageReader != null) {
            imageReader.close();
            imageReader = null;
        }
        if (mediaProjection != null) {
            mediaProjection.stop();
            mediaProjection = null;
        }
    }

    private void processImage(Image image) {
        Image.Plane[] planes = image.getPlanes();
        if (planes.length < 3) {
            return;
        }

        int width = image.getWidth();
        int height = image.getHeight();

        ByteBuffer yBuffer = planes[0].getBuffer();
        ByteBuffer uBuffer = planes[1].getBuffer();
        ByteBuffer vBuffer = planes[2].getBuffer();

        byte[] yData = new byte[yBuffer.remaining()];
        byte[] uData = new byte[uBuffer.remaining()];
        byte[] vData = new byte[vBuffer.remaining()];

        yBuffer.get(yData);
        uBuffer.get(uData);
        vBuffer.get(vData);

        sceneManager.pushVideoFrame(
                yData,
                uData,
                vData,
                width,
                height,
                planes[0].getRowStride(),
                planes[1].getRowStride(),
                planes[1].getPixelStride());
    }

    private void startAudioCapture() {
        if (audioCapturing) return;
        int channelConfig = audioChannelCount == 1 ? AudioFormat.CHANNEL_IN_MONO : AudioFormat.CHANNEL_IN_STEREO;
        int encoding = AudioFormat.ENCODING_PCM_16BIT;
        int minBuf = AudioRecord.getMinBufferSize(audioSampleRate, channelConfig, encoding);
        audioRecord = new AudioRecord(MediaRecorder.AudioSource.MIC, audioSampleRate, channelConfig, encoding, minBuf * 2);
        audioRecord.startRecording();
        audioCapturing = true;
        audioThread = new Thread(() -> {
            byte[] buffer = new byte[minBuf];
            while (audioCapturing) {
                int read = audioRecord.read(buffer, 0, buffer.length);
                if (read > 0) {
                    sceneManager.pushAudioFrame(buffer, read, audioSampleRate, audioChannelCount);
                }
            }
        }, "AudioCaptureThread");
        audioThread.start();
    }

    private void stopAudioCapture() {
        audioCapturing = false;
        if (audioThread != null) {
            try { audioThread.join(500); } catch (InterruptedException ignored) {}
            audioThread = null;
        }
        if (audioRecord != null) {
            try { audioRecord.stop(); audioRecord.release(); } catch (Exception ignored) {}
            audioRecord = null;
        }
    }

    private void toggleRecording() {
        if (!isRecording) {
            File outputFolder = new File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_MOVIES), "LiveOBSAndroid");
            if (!outputFolder.exists()) {
                outputFolder.mkdirs();
            }
            String outputPath = new File(outputFolder, "scene_recording.mp4").getAbsolutePath();
            sceneManager.startRecording(outputPath);
            startAudioCapture();
            isRecording = true;
            recordButton.setText("Stop Recording");
            statusText.setText("Recording to " + outputPath);
        } else {
            sceneManager.stopRecording();
            stopAudioCapture();
            isRecording = false;
            recordButton.setText("Start Recording");
            statusText.setText("Recording stopped.");
        }
    }

    private void toggleStreaming() {
        if (!isStreaming) {
            String url = streamUrlInput.getText().toString().trim();
            String key = streamKeyInput.getText().toString().trim();
            if (url.isEmpty()) {
                statusText.setText("Enter a valid RTMP URL.");
                return;
            }
            sceneManager.startStreaming(url, key);
            startAudioCapture();
            isStreaming = true;
            streamButton.setText("Stop Streaming");
            statusText.setText("Live streaming started.");
        } else {
            sceneManager.stopStreaming();
            stopAudioCapture();
            isStreaming = false;
            streamButton.setText("Start Streaming");
            statusText.setText("Streaming stopped.");
        }
    }

    private void createNotificationChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            NotificationChannel channel = new NotificationChannel("live_obs_channel", "LiveOBS", NotificationManager.IMPORTANCE_LOW);
            channel.setDescription("Live scene streaming service channel.");
            NotificationManager manager = getSystemService(NotificationManager.class);
            if (manager != null) {
                manager.createNotificationChannel(channel);
            }
        }
    }
}
