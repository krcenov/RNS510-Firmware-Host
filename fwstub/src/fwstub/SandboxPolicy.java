// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.io.File;
import java.io.FilePermission;
import java.net.SocketPermission;
import java.security.*;

/**
 * Everything allowed except leaving the sandbox: files are written or
 * deleted only under the sandbox drive, sockets only on this machine, no
 * programs started (but by the host's own code), the policy and security manager stay. Grants no static
 * permissions, so every check comes here.
 */
public class SandboxPolicy extends Policy {
    final String root;            // e.g. "R:\"

    SandboxPolicy(String root) { this.root = root.toUpperCase(); }

    @Override
    public PermissionCollection getPermissions(CodeSource cs) { return new Permissions(); }

    @Override
    public PermissionCollection getPermissions(ProtectionDomain pd) { return new Permissions(); }

    @Override
    public boolean implies(ProtectionDomain pd, Permission p) {
        if (p instanceof FilePermission) {
            String a = p.getActions();
            // programs: only the host's own code (fwstub.jar) runs any (Media: the SD card's
            // junction); a firmware frame on the stack still denies it
            if (a.contains("execute")) return isHost(pd);
            if (a.contains("write") || a.contains("delete")) return inside(p.getName());
            return true;
        }
        if (p instanceof SocketPermission) {
            String a = p.getActions();
            if (a.equals("resolve")) return true;
            String host = p.getName();
            int c = host.lastIndexOf(':');
            if (c > 0 && !host.endsWith("]")) host = host.substring(0, c);
            host = host.replace("[", "").replace("]", "").toLowerCase();
            return host.equals("localhost") || host.equals("127.0.0.1") || host.equals("0:0:0:0:0:0:0:1") || host.equals("::1");
        }
        if (p instanceof SecurityPermission && p.getName().equals("setPolicy")) return false;
        if (p instanceof RuntimePermission && p.getName().equals("setSecurityManager")) return false;
        return true;
    }

    static final java.net.URL HOST = SandboxPolicy.class.getProtectionDomain().getCodeSource().getLocation();

    static boolean isHost(ProtectionDomain pd) {
        return pd != null && pd.getCodeSource() != null && HOST != null && HOST.equals(pd.getCodeSource().getLocation());
    }

    boolean inside(String path) {
        if (path.equals("<<ALL FILES>>")) return false;
        // ".." resolved first: the firmware writes e.g. \\tffs0\\data\\..\\prsdata\\...
        String abs = new File(path.replace("/-", "").replace("\\-", "").replace("/*", "").replace("\\*", ""))
                .toPath().toAbsolutePath().normalize().toString().toUpperCase();
        return abs.startsWith(root) && !abs.contains("..");
    }
}
