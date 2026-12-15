#!/usr/bin/env python3
"""Escribe texto en una VM de QEMU por el monitor (sendkey) y saca capturas.
uso: qemu-type.py <socket> type "texto"   |   qemu-type.py <socket> shot /ruta.ppm"""
import socket, sys, time

SHIFT = {c: k for c, k in zip('!@#$%^&*()_+{}|:"<>?~', '1234567890-=[]\;\',./`')}
NAMES = {' ': 'spc', '/': 'slash', '.': 'dot', '-': 'minus', '_': 'minus', '|': 'backslash', '>': 'dot',
         '<': 'comma', ',': 'comma', ';': 'semicolon', ':': 'semicolon', '=': 'equal', '+': 'equal',
         '\\': 'backslash', "'": 'apostrophe', '"': 'apostrophe', '`': 'grave', '~': 'grave',
         '[': 'bracket_left', ']': 'bracket_right', '{': 'bracket_left', '}': 'bracket_right',
         '?': 'slash', '\n': 'ret', '*': '8', '&': '7', '(': '9', ')': '0', '$': '4', '#': '3',
         '@': '2', '!': '1', '%': '5', '^': '6'}

def keys(ch):
    if ch.isupper():
        return 'shift-' + ch.lower()
    if ch in NAMES:
        base = NAMES[ch]
        return ('shift-' + base) if (ch in SHIFT or ch in '_|><:"+{}?~*&($#@!%^)') else base
    return ch

def mon(path):
    s = socket.socket(socket.AF_UNIX); s.connect(path); s.settimeout(1)
    try: s.recv(4096)
    except Exception: pass
    return s

def cmd(s, c):
    s.send((c + '\n').encode()); time.sleep(0.05)
    try: s.recv(4096)
    except Exception: pass

sock, action, arg = sys.argv[1], sys.argv[2], sys.argv[3]
s = mon(sock)
if action == 'type':
    for ch in arg.replace('\\n', '\n'):
        cmd(s, 'sendkey ' + keys(ch)); time.sleep(0.12)
elif action == 'shot':
    cmd(s, 'screendump ' + arg); time.sleep(1.5)
