package io.mininxd.nfsu2;

import java.io.File;

/** Resolves the game SKU against the installed regional car assets. */
final class RegionAssets {
    static final int EUROPE = 1;
    static final int NORTH_AMERICA = 0;
    static final int AUTO = -1;
    final int cars;
    private final boolean rowTexturesOnly;

    RegionAssets(File root) {
        File carsDir = child(root, "CARS");
        cars = (hasCar(carsDir, "CORSA") ? 1 : 0)
                | (hasCar(carsDir, "PEUGOT106") ? 2 : 0)
                | (hasCar(carsDir, "CIVIC") ? 4 : 0)
                | (hasCar(carsDir, "RSX") ? 8 : 0);

        File global = child(root, "GLOBAL");
        rowTexturesOnly = ((hasFile(global, "GlobalTexturesROW.bin") || hasFile(root, "GlobalTexturesROW.bin"))
                && !hasFile(global, "GlobalTexturesNA.bin") && !hasFile(root, "GlobalTexturesNA.bin"));
    }

    int resolve(int requested) {
        boolean europeComplete = (cars & 3) == 3;
        boolean americaComplete = (cars & 12) == 12;
        if (europeComplete != americaComplete) return europeComplete ? EUROPE : NORTH_AMERICA;
        if (requested == EUROPE || requested == NORTH_AMERICA) return requested;
        return rowTexturesOnly ? EUROPE : AUTO;
    }

    private static boolean hasCar(File cars, String name) {
        File car = child(cars, name);
        return hasFile(car, "GEOMETRY.BIN") && hasFile(car, "TEXTURES.BIN");
    }

    private static boolean hasFile(File parent, String name) {
        File file = child(parent, name);
        return file != null && file.isFile() && file.length() > 0;
    }

    private static File child(File parent, String name) {
        if (parent == null) return null;
        File exact = new File(parent, name);
        if (exact.exists()) return exact;
        String[] names = parent.list();
        if (names != null) {
            for (String candidate : names) {
                if (candidate.equalsIgnoreCase(name)) return new File(parent, candidate);
            }
        }
        return null;
    }
}
