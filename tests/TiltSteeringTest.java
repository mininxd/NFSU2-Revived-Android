package io.mininxd.nfsu2;

public final class TiltSteeringTest {
    private static long timestamp = 1_000_000_000L;

    private static float sample(TiltSteering tilt, double degrees, float deadzone,
                                float fullLock, float curve, boolean invert, int hz) {
        double radians = Math.toRadians(degrees);
        timestamp += 1_000_000_000L / hz;
        return tilt.process((float) (9.80665 * Math.sin(radians)), 0f,
                (float) (9.80665 * Math.cos(radians)), timestamp, deadzone, fullLock, curve, invert);
    }

    private static float settled(double angle, float deadzone, float fullLock, float curve, boolean invert) {
        TiltSteering tilt = new TiltSteering();
        sample(tilt, 0, deadzone, fullLock, curve, invert, 50);
        float result = 0;
        for (int i = 0; i < 100; i++) result = sample(tilt, angle, deadzone, fullLock, curve, invert, 50);
        return result;
    }

    private static float settled(double angle) { return settled(angle, 2, 30, 0.65f, false); }
    private static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    public static void main(String[] args) {
        check(settled(1) == 0f, "one degree must remain in the deadzone");
        check(settled(1.9, 2, 10, 0.65f, false) == 0f, "full-lock angle must not shrink the deadzone");
        float slight = settled(5), medium = settled(15);
        check(slight > 0 && slight < 0.1f, "small turn must be proportional");
        check(medium > slight && medium < 0.5f, "half angle must not give full lock");
        check(settled(31) > 0.999f, "full lock at about thirty degrees");
        check(Math.abs(settled(-15) + medium) < 0.0001f, "symmetric steering");
        check(Math.abs(settled(15, 2, 30, 0.65f, true) + medium) < 0.0001f, "inversion");
        check(settled(4.9, 5, 30, 0.65f, false) == 0f, "custom deadzone");
        check(settled(6, 5, 30, 0.65f, false) > 0f, "custom deadzone edge");
        check(settled(20, 2, 20, 0.65f, false) > 0.999f, "custom full-lock angle");
        check(settled(20, 2, 40, 0.65f, false) < 0.5f, "larger angle reduces sensitivity");
        float linear = settled(16, 2, 30, 0, false), cubic = settled(16, 2, 30, 1, false);
        check(Math.abs(linear - 0.5f) < 0.001f, "linear curve at half usable range");
        check(Math.abs(cubic - 0.125f) < 0.001f, "cubic curve at half usable range");
        check(settled(31, 2, 30, 1, false) > 0.999f, "softness preserves full lock");
        check(settled(0.5, 0, 30, 0, false) > 0f, "zero deadzone option");
        check(settled(40, 100, -5, 2, false) <= 1f, "invalid settings are bounded");
        TiltSteering tilt = new TiltSteering();
        check(sample(tilt, 20, 2, 30, 0.65f, false, 50) == 0f, "calibrate held playing position");
        for (int i = 0; i < 50; i++) check(sample(tilt, 20, 2, 30, 0.65f, false, 50) == 0f, "held neutral");
        tilt.reset();
        check(sample(tilt, -12, 2, 30, 0.65f, false, 50) == 0f, "reset recalibrates");
        check(tilt.process(Float.NaN, 0f, 9.8f, timestamp + 1, 2, 30, 0.65f, false) == 0f, "invalid reading");
        check(tilt.process(0f, 0f, 0f, timestamp + 1, 2, 30, 0.65f, false) == 0f, "free fall");
        check(sample(tilt, 0, Float.NaN, 30, 0.65f, false, 50) == 0f, "invalid configuration");
        TiltSteering slow = new TiltSteering(), fast = new TiltSteering();
        sample(slow, 0, 2, 30, 0.65f, false, 50);
        long start = timestamp;
        float slowResult = 0f;
        for (int i = 0; i < 10; i++) slowResult = sample(slow, 15, 2, 30, 0.65f, false, 50);
        timestamp = start;
        sample(fast, 0, 2, 30, 0.65f, false, 100);
        float fastResult = 0f;
        for (int i = 0; i < 20; i++) fastResult = sample(fast, 15, 2, 30, 0.65f, false, 100);
        check(Math.abs(slowResult - fastResult) < 0.001f, "smoothing independent of sensor rate");
        System.out.println("TiltSteering: configurable deadzone/full-lock/curve, calibration, proportional response, inversion, reset, invalid input and sensor rates passed");
    }
}
