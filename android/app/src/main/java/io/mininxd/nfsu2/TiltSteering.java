package io.mininxd.nfsu2;

final class TiltSteering {
    private static final double FILTER_SECONDS = 0.08;
    private boolean calibrated;
    private double neutral, filtered;
    private long lastTimestamp;

    void reset() {
        calibrated = false;
        lastTimestamp = 0;
    }

    float process(float horizontal, float vertical, float depth, long timestamp,
                  float deadzoneDegrees, float fullLockDegrees, float curveWeight, boolean invert) {
        if (!Float.isFinite(horizontal) || !Float.isFinite(vertical) || !Float.isFinite(depth)
                || !Float.isFinite(deadzoneDegrees) || !Float.isFinite(fullLockDegrees)
                || !Float.isFinite(curveWeight) || timestamp <= 0) return 0f;
        double gravity = Math.sqrt(horizontal * (double) horizontal
                + vertical * (double) vertical + depth * (double) depth);
        if (gravity < 1.0) return 0f;
        double angle = Math.toDegrees(Math.atan2(horizontal, Math.hypot(vertical, depth)));
        if (!calibrated) {
            neutral = filtered = angle;
            lastTimestamp = timestamp;
            calibrated = true;
            return 0f;
        }
        if (timestamp <= lastTimestamp) return 0f;
        double dt = Math.min(0.1, (timestamp - lastTimestamp) * 1e-9);
        lastTimestamp = timestamp;
        filtered += (1.0 - Math.exp(-dt / FILTER_SECONDS)) * (angle - filtered);
        double deviation = filtered - neutral;
        double deadzone = Math.max(0.0, Math.min(8.0, deadzoneDegrees));
        double fullLock = Math.max(10.0, Math.min(60.0, fullLockDegrees));
        double weight = Math.max(0.0, Math.min(1.0, curveWeight));
        double magnitude = Math.max(0.0, Math.min(1.0,
                (Math.abs(deviation) - deadzone) / (fullLock - deadzone)));
        double curved = (1.0 - weight) * magnitude + weight * magnitude * magnitude * magnitude;
        return (float) (Math.copySign(curved, deviation) * (invert ? -1.0 : 1.0));
    }
}
