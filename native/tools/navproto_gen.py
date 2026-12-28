# Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
# Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
"""Protocol table for native/src/navserver (the navigation engine stand-in),
read from the firmware's own navigation API (decompiled vdo/nav/api: message
classes, client proxies and their futures).

For every request message: its id and class, and the response message the
client's future waits for (id and class); "id@handle" rows give a root
object's own response where it differs. Then the wire layout of every type
and message, from their decode() methods (what the client reads):
  T class class_id super field:code ...   (a type)
  M class message_id super field:code ... (a message; fields after the header)
  E enum NAME=id ...
codes: i l s b h y f d (int, long, string, boolean, short, byte, float,
double), e<enum> (enum id), o<type> (is-null flag, long class id, fields),
O<type> (fields only), a<element code> (is-null flag, int count, elements);
an int field named ...__H is an object handle. The table is written at run
time from the user's firmware and is not part of the repository.

Usage: navproto_gen.py <decompiled source root> <output file>
"""

import os
import re
import sys


def method_body(src, signature):
    """The text of the first method whose header contains `signature`."""
    k = src.find(signature)
    if k < 0:
        return None
    k = src.find("{", k)
    depth, j = 0, k
    while j < len(src):
        if src[j] == "{":
            depth += 1
        elif src[j] == "}":
            depth -= 1
            if depth == 0:
                return src[k + 1:j]
        j += 1
    return None


READ_CODE = {"readInt": "i", "readLong": "l", "readString": "s", "readEntity": "s", "readBoolean": "b",
             "readShort": "h", "readUShort": "h", "readByte": "y", "readUByte": "y", "readFloat": "f",
             "readDouble": "d", "readUTF": "h"}


def brace_block(text, k):
    """(inside, end) of the brace block opening at text[k] == "{"."""
    depth = 0
    for j in range(k, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[k + 1:j], j + 1
    return text[k + 1:], len(text)


def statement_end(text, i):
    depth = 0
    for j in range(i, len(text)):
        c = text[j]
        if c in "([":
            depth += 1
        elif c in ")]":
            depth -= 1
        elif c == ";" and depth == 0:
            return j + 1
    return len(text)


def decode_fields(body, resolve):
    """A decode() body as [(field, code)]: codes i l s b h y f d (plain reads), e<Enum>
    (enum id, int), o<Type> (is-null flag, long class id, the object's fields),
    O<Type> (the object's fields only), a<element code> (is-null flag, int count,
    the elements)."""
    out, i = [], 0
    while i < len(body):
        while i < len(body) and body[i] in " \t\r\n":
            i += 1
        if i >= len(body):
            break
        if body.startswith("if (!pr.readIsNull(is))", i):
            then, j = brace_block(body, body.index("{", i))
            k = j
            while k < len(body) and body[k] in " \t\r\n":
                k += 1
            if body.startswith("else", k):
                _, j = brace_block(body, body.index("{", k))
            arr = re.search(r"this\.(?:m_)?(\w+) = new [\w.]+\[(?:pr\.readInt\(is\)|count)\]", then)
            lst = re.search(r"this\.(?:m_)?(\w+) = new (?:java\.util\.)?(?:LinkedList|ArrayList|Vector)\(", then)
            if arr or lst:
                arr = arr or lst
                loop = then[then.index("for"):]
                out.append((arr.group(1), "a" + element_code(loop, resolve)))
            else:
                m = re.search(r"this\.(?:m_)?(\w+) = \(([\w.]+)\)[\w.]+\.createObject", then)
                if m:
                    out.append((m.group(1), "o" + resolve(m.group(2))))
            i = j
            continue
        if body.startswith("for", i) or body.startswith("while", i):
            _, i = brace_block(body, body.index("{", i))
            continue
        j = statement_end(body, i)
        s = body[i:j]
        i = j
        m = re.match(r"this\.(?:m_)?(\w+) = \((\w[\w.]*)\)Enum\.getEnum\(", s)
        if m:
            out.append((m.group(1), "e" + resolve(m.group(2))))
            continue
        m = re.match(r"this\.(?:m_)?(\w+)\.setValue\(pr\.readInt\(is\)\)", s)
        if m:
            out.append((m.group(1), "i"))
            continue
        m = re.match(r"this\.(?:m_)?(\w+) = pr\.(\w+)\(is\)", s)
        if m and m.group(2) in READ_CODE:
            out.append((m.group(1), READ_CODE[m.group(2)]))
            continue
        m = re.match(r"this\.(?:m_)?(\w+)\.decode\(is, pr\)", s)
        if m:
            # an embedded object (no is-null flag): its type from the earlier "new T()"
            t = re.search(r"this\.(?:m_)?" + m.group(1) + r" = new ([\w.]+)\(\)", body)
            out.append((m.group(1), "O" + resolve(t.group(1)) if t else "O?"))
            continue
        if "pr.read" in s:
            out.append(("?", "?" + s.strip()[:40].replace(" ", "")))
    return out


def element_code(loop, resolve):
    """The code of an array element from its for loop."""
    inner, _ = brace_block(loop, loop.index("{"))
    m = re.search(r"\(([\w.]+)\)[\w.]+\.createObject", inner) or \
        (re.search(r"\(\(([\w.]+)\)this\.(?:m_)?\w+\.get\(", inner) if "createObject" in inner else None)
    if m:
        return "o" + resolve(m.group(1))
    m = re.search(r"\((\w[\w.]*)\)Enum\.getEnum\(", inner)
    if m:
        return "e" + resolve(m.group(1))
    m = re.search(r"pr\.(\w+)\(is\)", inner)
    return READ_CODE.get(m.group(1), "?") if m else "?"


def schema(root):
    """Lines for every class of vdo/nav with a decode(): types (T class id super fields)
    and messages (M id super fields); E lines list each enum's constants."""
    lines = []
    for dirpath, _, files in os.walk(os.path.join(root, "vdo", "nav")):
        pkg = os.path.relpath(dirpath, root).replace(os.sep, ".")
        for f in sorted(files):
            if not f.endswith(".java"):
                continue
            src = open(os.path.join(dirpath, f), encoding="utf-8", errors="replace").read()
            name = pkg + "." + f[:-5]
            imports = dict((n.split(".")[-1], n) for n in re.findall(r"import ([\w.]+);", src))

            def resolve(t, imports=imports, pkg=pkg):
                return t if "." in t else imports.get(t, pkg + "." + t)

            consts = re.findall(r"public static final \w+ (\w+) = new \w+\(\s*(-?\d+),\s*\"", src)   # one line or several
            if consts and "extends Enum" in src:
                lines.append("E %s %s" % (name, " ".join("%s=%s" % c for c in consts)))
                continue
            body = method_body(src, "public void decode(InputStream is, CodecReader pr)")
            if body is None:
                continue
            ext = re.search(r"class \w+ extends ([\w.]+)", src)
            sup = resolve(ext.group(1)) if ext and "super.decode(is, pr)" in body else "-"
            fields = " ".join("%s:%s" % fc for fc in decode_fields(body.replace("super.decode(is, pr);", ""), resolve))
            mid = re.search(r"public static final int ID = (-?\d+);", src)
            cid = re.search(r"public long getClassId\(\) \{\s*return (-?\d+)L;", src)
            if mid:
                lines.append("M %s %s %s %s" % (name, mid.group(1), sup, fields or "-"))
            else:
                lines.append("T %s %s %s %s" % (name, cid.group(1) if cid else "-", sup, fields or "-"))
    return lines


VOID = "vdo.nav.cfc.messaging.msg.MsgResultVoid"


def main(root, out):
    api = os.path.join(root, "vdo", "nav", "api")
    messages = {}                    # simple class name (package-qualified) -> (id, fields)
    for dirpath, _, files in os.walk(api):
        d = dirpath.replace("\\", "/")
        if not (d.endswith("/msg") or d.endswith("/shared/messaging")):
            continue
        pkg = os.path.relpath(dirpath, root).replace(os.sep, ".")
        for f in files:
            if not f.endswith(".java"):
                continue
            src = open(os.path.join(dirpath, f), encoding="utf-8", errors="replace").read()
            m = re.search(r"public static final int ID = (-?\d+);", src)
            if not m:
                continue
            messages[pkg + "." + f[:-5]] = (int(m.group(1)), None)

    # futures: future class -> response class it casts its result to
    future_rsp = {}
    for dirpath, _, files in os.walk(api):
        if not dirpath.replace("\\", "/").endswith("/future"):
            continue
        pkg = os.path.relpath(dirpath, root).replace(os.sep, ".")
        for f in files:
            src = open(os.path.join(dirpath, f), encoding="utf-8", errors="replace").read()
            m = re.search(r"\((\w+Rsp)\)super\.resultMsg", src)
            if m:
                imp = re.search(r"import ([\w.]+\." + m.group(1) + ");", src)
                future_rsp[pkg + "." + f[:-5]] = imp.group(1) if imp else None

    # root objects: proxy class -> its fixed handle (new XProxy(model, N) in the controllers)
    roots = {}
    for dirpath, _, files in os.walk(os.path.join(root, "vdo", "nav")):
        for f in files:
            if f.endswith(".java"):
                src = open(os.path.join(dirpath, f), encoding="utf-8", errors="replace").read()
                for m in re.finditer(r"new (\w+Proxy)\(\w+, (\d+)\)", src):
                    roots[m.group(1)] = int(m.group(2))

    # proxies: request class -> future class; a request some proxies answer differently
    # (by_proxy: request -> [(proxy, future)]) gets "id@handle" rows for root objects
    pairs, by_proxy = {}, {}
    for dirpath, _, files in os.walk(api):
        if not dirpath.replace("\\", "/").endswith("/proxy"):
            continue
        for f in files:
            src = open(os.path.join(dirpath, f), encoding="utf-8", errors="replace").read()
            imports = dict((n.split(".")[-1], n) for n in re.findall(r"import ([\w.]+);", src))
            for m in re.finditer(r"(\w+Req) msg = new \1\(\);", src):
                req = m.group(1)
                call = re.compile(r"requestResponse\(msg, new (\w+)\(").search(src, m.end(), m.end() + 2000)
                if not call:
                    continue
                fut = call.group(1)
                rq, fu = imports.get(req), imports.get(fut)
                if rq and fu:
                    pairs[rq] = fu
                    by_proxy.setdefault(rq, []).append((f[:-5], fu))

    lines, unmatched = [], 0
    for rq, (rid, _) in sorted(messages.items(), key=lambda kv: kv[1][0]):
        if not rq.endswith("Req"):
            continue
        rsp = rq[:-3] + "Rsp" if rq[:-3] + "Rsp" in messages else None    # XReq -> XRsp, same package
        if rsp is None:
            fut = pairs.get(rq)
            rsp = future_rsp.get(fut) if fut else None
        if rsp and rsp in messages:
            lines.append("%d %s %d %s" % (rid, rq, messages[rsp][0], rsp))
            for proxy, fut in by_proxy.get(rq, []):
                alt = future_rsp.get(fut)
                if alt and alt != rsp and alt in messages and proxy in roots:
                    lines.append("%d@%d %s %d %s" % (rid, roots[proxy], rq, messages[alt][0], alt))
        else:
            # a void call (VoidFuture): any reply with its sequence id completes it;
            # MsgResultVoid (17, header only) is known to every port's response factory
            unmatched += 1
            lines.append("%d %s 17 %s" % (rid, rq, VOID))
    # the messaging framework's own model messages (vdo.nav.cfc DefaultRequestMessageFactory):
    # begin / end read or update are void calls; registering for an aspect returns the
    # new listener's id (MsgResultInt)
    model = "vdo.nav.cfc.model.msg."
    lines[:0] = ["8 %sMsgModelBeginRead 17 %s" % (model, VOID), "9 %sMsgModelBeginUpdate 17 %s" % (model, VOID),
                 "10 %sMsgModelDeregisterForAspect 17 %s" % (model, VOID), "11 %sMsgModelEndRead 17 %s" % (model, VOID),
                 "12 %sMsgModelEndUpdate 17 %s" % (model, VOID),
                 "13 %sMsgModelRegisterForAspect 20 vdo.nav.cfc.messaging.msg.MsgResultInt" % model]
    types = schema(root)
    with open(out, "w", encoding="utf-8") as fo:
        fo.write("# request_id[@handle] request response_id response (navproto_gen.py)\n")
        fo.write("\n".join(lines) + "\n")
        fo.write("# the wire layout of every type and message (decode()): T name class_id super fields,\n"
                 "# M name message_id super fields, E enum constants\n")
        fo.write("\n".join(types) + "\n")
    print("%d messages, %d requests, %d answered with MsgResultVoid -> %s"
          % (len(messages), sum(1 for k in messages if k.endswith("Req")), unmatched, out))


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
