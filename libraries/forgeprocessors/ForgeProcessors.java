import java.io.File;
import java.io.IOException;
import java.lang.reflect.InvocationTargetException;
import java.net.Proxy;
import java.net.URL;
import java.net.URLConnection;
import java.net.URLStreamHandler;
import java.net.URLStreamHandlerFactory;

public final class ForgeProcessors {
    private static final class OfflineHandler extends URLStreamHandler {
        @Override
        protected URLConnection openConnection(URL url) throws IOException {
            throw new IOException("Not downloading " + url + " in Offline Mode");
        }

        @Override
        protected URLConnection openConnection(URL url, Proxy proxy) throws IOException {
            return openConnection(url);
        }
    }

    /** Makes every attempt to use the network fail immediately */
    private static void goOffline() {
        URL.setURLStreamHandlerFactory(new URLStreamHandlerFactory() {
            @Override
            public URLStreamHandler createURLStreamHandler(String protocol) {
                return protocol.startsWith("http") || protocol.equals("ftp") ? new OfflineHandler() : null;
            }
        });
        // whatever does not use URLs ends up at a proxy which does not exist
        for (String protocol : new String[] { "http", "https" }) {
            System.setProperty(protocol + ".proxyHost", "127.0.0.1");
            System.setProperty(protocol + ".proxyPort", "1");
        }
        System.setProperty("socksProxyHost", "127.0.0.1");
        System.setProperty("socksProxyPort", "1");
    }

    public static void main(String[] args) {
        int rc = 1;
        try {
            if (args.length < 3) {
                System.err.println("Usage: ForgeProcessors <librariesDir> <minecraftJar> <installerJar>");
                System.exit(1);
            }
            if (Boolean.getBoolean("forgeprocessors.offline")) {
                goOffline();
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
