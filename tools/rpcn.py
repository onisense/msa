#!/usr/bin/env python3
"""Аккаунт RPCN: завести, проверить вход, хранить для игры.

RPCN — сеть игроков RPCS3. Игре от неё нужен вход и билет, который потом смотрят серверы самой игры. Входит в сеть сама
игра (repo/libs/network/np_rpcn.c), здесь — только аккаунт. Файл аккаунта открыт одному владельцу; вместо пароля в нём
строка, которую из пароля делает и RPCS3: сам пароль нигде не остаётся.
"""
import hashlib
import os
import re
import socket
import ssl
import struct
from tongue import tr

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ACCOUNT = os.path.join(ROOT, "profile", "rpcn", "account")
HOST, PORT, VERSION, WAIT = "np.rpcs3.net", 31313, 34, 12
LOGIN, CREATE, SEND_TOKEN = 0, 2, 4
SALT = b"No matter where you go, everybody's connected."
PICTURE = "https://rpcs3.net/cdn/netplay/DefaultAvatar.png"      # её же ставит RPCS3
TROUBLE = {
    3: tr("Сервер не принял имя или почту"),
    4: tr("Слишком часто. Попробуй позже"),
    5: tr("Сервер не пустил и не объяснил почему"),
    6: tr("В этот аккаунт уже кто-то вошёл. Закрой RPCS3 или подожди минуту"),
    7: tr("Такого имени на сервере нет"),
    8: tr("Пароль не подходит"),
    9: tr("Код из письма не подходит"),
    10: tr("Сервер не смог завести аккаунт"),
    11: tr("Это имя уже занято"),
    12: tr("Эту почтовую службу сервер не принимает"),
    13: tr("На эту почту аккаунт уже есть"),
    24: tr("На сервере сбой. Попробуй позже"),
    25: tr("Сервер не смог отправить письмо"),
}


class RpcnError(Exception):
    pass


def derive(password):
    """То, что уходит на сервер вместо пароля."""
    return hashlib.pbkdf2_hmac("sha3_256", password.encode(), SALT, 200_000).hex().upper()


def good_name(text):
    return bool(re.fullmatch(r"[A-Za-z][A-Za-z0-9_-]{2,15}", text or ""))


def good_mail(text):
    return bool(re.fullmatch(r"[^\s@]+@[^\s@]+\.[^\s@]+", text or ""))


def good_token(text):
    return bool(re.fullmatch(r"[A-Z0-9]{16}", text or ""))


def split_host(text):
    """«имя» или «имя:порт» → (имя, порт) или None."""
    m = re.fullmatch(r"([A-Za-z0-9](?:[A-Za-z0-9.-]*[A-Za-z0-9])?)(?::([0-9]{1,5}))?", (text or "").strip())
    port = int(m[2] or PORT) if m else 0
    return (m[1], port) if 0 < port < 65536 else None


# ---------------------------------------------------------------------- хранение
def load():
    try:
        with open(ACCOUNT, encoding="utf-8") as f:
            got = dict(line.rstrip("\n").split("=", 1) for line in f if "=" in line)
    except (OSError, UnicodeDecodeError):
        return None
    if not (split_host(got.get("host")) and good_name(got.get("npid")) and re.fullmatch(r"[0-9A-F]{64}", got.get("password", ""))):
        return None
    return {"host": got["host"], "npid": got["npid"], "password": got["password"], "token": got["token"] if good_token(got.get("token")) else ""}


def save(account):
    folder = os.path.dirname(ACCOUNT)
    os.makedirs(folder, mode=0o700, exist_ok=True)
    part = ACCOUNT + ".part"
    if os.path.lexists(part):
        os.remove(part)
    with os.fdopen(os.open(part, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "w", encoding="utf-8") as f:
        f.write("".join(f"{k}={account[k]}\n" for k in ("host", "npid", "password", "token")))
    os.replace(part, ACCOUNT)


def forget():
    if os.path.exists(ACCOUNT):
        os.remove(ACCOUNT)


def rpcs3_file():
    if os.name == "nt":                     # там настройки лежат рядом с программой, её выбирают на странице «Установка»
        base = os.environ.get("RPCS3_DIR") or ""
        return next((p for p in (os.path.join(base, d, "rpcn.yml") for d in ("config", "")) if base and os.path.exists(p)), None)
    base = os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config")
    path = os.path.join(base, "rpcs3", "rpcn.yml")
    return path if os.path.exists(path) else None


def from_rpcs3():
    """Аккаунт, который уже настроен в RPCS3. Файл только читается."""
    path = rpcs3_file()
    try:
        with open(path or "", encoding="utf-8") as f:
            got = dict(re.findall(r"^(\w+):[ \t]*[\"']?([^\"'\r\n]*?)[\"']?[ \t]*$", f.read(), re.M))
    except (OSError, UnicodeDecodeError):
        raise RpcnError(tr("Настройки RPCN в RPCS3 не нашлись")) from None
    if not (good_name(got.get("NPID")) and re.fullmatch(r"[0-9A-Fa-f]{64}", got.get("Password", ""))):
        raise RpcnError(tr("В RPCS3 аккаунт RPCN не настроен"))
    return {"host": got["Host"] if split_host(got.get("Host")) else HOST, "npid": got["NPID"], "password": got["Password"].upper(),
            "token": got.get("Token", "") if good_token(got.get("Token")) else ""}


# ---------------------------------------------------------------------- разговор с сервером
class Line:
    def __init__(self, host):
        name, port = split_host(host) or (None, None)
        if not name:
            raise RpcnError(tr("Адрес сервера RPCN выглядит так: np.rpcs3.net"))
        tls = ssl.create_default_context()
        tls.check_hostname, tls.verify_mode = False, ssl.CERT_NONE         # у RPCN сертификат свой, RPCS3 его тоже не проверяет
        try:
            raw = socket.create_connection((name, port), WAIT)
        except socket.gaierror:
            raise RpcnError(tr("Такого адреса нет, или нет интернета")) from None
        except OSError:
            raise RpcnError(tr("Сервер RPCN не отвечает")) from None
        try:
            self.sock = tls.wrap_socket(raw, server_hostname=name)
            kind, _, _, body = self.hear()
        except (OSError, RpcnError):
            raw.close()
            raise RpcnError(tr("Сервер отвечает не как RPCN")) from None
        version = struct.unpack("<I", body[:4])[0] if kind == 3 and len(body) >= 4 else 0
        if version != VERSION:
            self.sock.close()
            raise RpcnError(tr("У сервера версия {}, а порт знает {}. Нужен порт поновее").format(version, VERSION))

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.sock.close()

    def take(self, n):
        out = b""
        while len(out) < n:
            part = self.sock.recv(n - len(out))
            if not part:
                raise RpcnError(tr("Сервер оборвал связь"))
            out += part
        return out

    def hear(self):
        kind, command, size, ident = struct.unpack("<BHIQ", self.take(15))
        if not 15 <= size <= 1 << 20:
            raise RpcnError(tr("Сервер прислал непонятный ответ"))
        return kind, command, ident, self.take(size - 15)

    def ask(self, command, *texts):
        """Один вопрос. None — всё хорошо, иначе что не так."""
        body = b"".join(t.encode() + b"\0" for t in texts)
        try:
            self.sock.sendall(struct.pack("<BHIQ", 0, command, 15 + len(body), 0x100000001) + body)
            while True:
                kind, _, ident, got = self.hear()
                if kind == 1 and ident == 0x100000001:
                    break
        except OSError:
            raise RpcnError(tr("Сервер оборвал связь")) from None
        if not got:
            raise RpcnError(tr("Сервер прислал непонятный ответ"))
        if got[0]:
            raise RpcnError(TROUBLE.get(got[0], tr("Сервер отказал, код {}").format(got[0])))


def check(account):
    """Удаётся ли войти."""
    with Line(account["host"]) as line:
        line.ask(LOGIN, account["npid"], account["password"], account["token"])


def create(account, mail):
    with Line(account["host"]) as line:
        line.ask(CREATE, account["npid"], account["password"], account["npid"], PICTURE, mail)


def resend(account):
    """Прислать код ещё раз."""
    with Line(account["host"]) as line:
        line.ask(SEND_TOKEN, account["npid"], account["password"])
