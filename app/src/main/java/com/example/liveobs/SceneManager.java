package com.example.liveobs;

public class SceneManager {
    static {
        System.loadLibrary("liveobsengine");
    }

    public native void initEngine(int width, int height);
    public native void setCaptureResolution(int width, int height);
    public native void addCameraSource();
    public native void addScreenSource();
    public native void startRecording(String outputPath);
    public native void stopRecording();
    public native void startStreaming(String rtmpUrl, String streamKey);
    public native void stopStreaming();
    public native void pushVideoFrame(byte[] y, byte[] u, byte[] v,
                                      int width, int height,
                                      int yRowStride, int uvRowStride,
                                      int uvPixelStride);
    public native void pushAudioFrame(byte[] pcm, int length, int sampleRate, int channelCount);
}
