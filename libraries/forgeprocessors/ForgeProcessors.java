import java.io.File;
import java.lang.reflect.InvocationTargetException;

public final class ForgeProcessors {
    public static void main(String[] args) {
        int rc = 1;
        try {
            if (args.length < 3) {
                System.err.println("Usage: ForgeProcessors <librariesDir> <minecraftJar> <installerJar>");
                System.exit(1);
            }
            File libs = new File(args[0]).getAbsoluteFile();
            File mc = new File(args[1]).getAbsoluteFile();
            File installer = new File(args[2]).getAbsoluteFile();
            Class<?> c = Class.forName("io.github.zekerzhayard.forgewrapper.installer.Installer");
            c.getMethod("getData", File.class).invoke(null, libs);
            boolean ok = (Boolean) c.getMethod("install", File.class, File.class, File.class)
                                    .invoke(null, libs, mc, installer);
            rc = ok ? 0 : 1;
        } catch (InvocationTargetException e) {
            if (e.getCause() != null) {
                e.getCause().printStackTrace();
            } else {
                e.printStackTrace();
            }
        } catch (Throwable t) {
            t.printStackTrace();
        }
        System.out.flush();
        System.err.flush();
        System.exit(rc);
    }
}
