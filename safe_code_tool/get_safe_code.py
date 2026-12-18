#!/usr/bin/env python3
"""Извлечение PIN-кода (SAFE) и базовой диагностики из бэкапа R340G (PSS)."""

import os
import struct
import sys

TARGET_FILE = "V_EOL_PSS_SAFE_CODE_PASSWORD.pss"
LOCK_FILE = "HMI_SYSTEM_SAFECODE_LOCK_STATE_PSS_BLK.pss"
ATTEMPT_FILE = "HMI_SYSTEM_SAFECODE_REMAINING_ATTEMPT_PSS_BLK.pss"
CODING_FILE = "DIAG_PSS_CODING.pss"


def read_pss_payload(path):
    """Читает PSS-блок с 8-байтным заголовком и возвращает payload."""
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 8:
        raise ValueError(f"Файл слишком короткий ({len(data)} байт): {path}")
    payload_len = struct.unpack_from(">H", data, 2)[0]
    if len(data) < 8 + payload_len:
        raise ValueError(
            f"Неполный PSS-блок в {path}: ожидалось {8 + payload_len} байт, найдено {len(data)}"
        )
    return data[8 : 8 + payload_len]


def parse_safe_code(pss_path):
    """Извлекает 4-значный PIN-код (SAFE) и служебный флаг из V_EOL_PSS_SAFE_CODE_PASSWORD.pss."""
    payload = read_pss_payload(pss_path)
    if len(payload) != 5:
        raise ValueError(
            f"Ожидалась длина данных 5 байт в {pss_path}, получено {len(payload)}"
        )
    flag = payload[0]
    digits = payload[1:5]
    if not all(0 <= d <= 9 for d in digits):
        raise ValueError(
            f"Некорректные цифры кода в {pss_path}: {list(digits)}"
        )
    code = "".join(str(d) for d in digits)
    return code, flag, payload


def find_pss_candidates(start_path):
    """Находит файлы V_EOL_PSS_SAFE_CODE_PASSWORD.pss по переданному пути или рядом со скриптом."""
    if start_path:
        target = os.path.abspath(start_path)
        if os.path.isfile(target):
            return [target]
        if not os.path.isdir(target):
            raise FileNotFoundError(f"Путь не найден: {start_path}")
        roots = [target]
    else:
        script_dir = os.path.dirname(os.path.abspath(__file__))
        default_backup = os.path.join(script_dir, "backup_5516")
        roots = [default_backup] if os.path.isdir(default_backup) else [script_dir]

    found = []
    for base in roots:
        for sub in ("pss1", "pss2"):
            direct = os.path.join(base, sub, TARGET_FILE)
            if os.path.isfile(direct):
                found.append(direct)
        if not found:
            direct_here = os.path.join(base, TARGET_FILE)
            if os.path.isfile(direct_here):
                found.append(direct_here)
        if not found:
            for root, dirs, files in os.walk(base):
                dirs.sort()
                if TARGET_FILE in files:
                    found.append(os.path.join(root, TARGET_FILE))
    # Убрать дубликаты, сохраняя порядок
    unique = []
    for p in found:
        ap = os.path.abspath(p)
        if ap not in unique:
            unique.append(ap)
    return unique


def print_extra_info(pss_dir):
    """Выводит статус блокировки, оставшиеся попытки и кодировку, если файлы лежат рядом."""
    lock_path = os.path.join(pss_dir, LOCK_FILE)
    if os.path.isfile(lock_path):
        try:
            pl = read_pss_payload(lock_path)
            if len(pl) >= 1:
                state = "разблокирована" if pl[0] == 0 else f"заблокирована (код {pl[0]})"
                print(f"Статус блокировки: {state} (байт: {pl[0]})")
        except Exception as e:
            print(f"Не удалось прочитать {LOCK_FILE}: {e}")

    att_path = os.path.join(pss_dir, ATTEMPT_FILE)
    if os.path.isfile(att_path):
        try:
            pl = read_pss_payload(att_path)
            if len(pl) >= 1:
                print(f"Оставшиеся попытки ввода: {pl[0]}")
        except Exception as e:
            print(f"Не удалось прочитать {ATTEMPT_FILE}: {e}")

    cod_path = os.path.join(pss_dir, CODING_FILE)
    if os.path.isfile(cod_path):
        try:
            pl = read_pss_payload(cod_path)
            short_hex = pl[:7].hex().upper()
            trimmed = pl.rstrip(b"\x00")
            full_hex = (trimmed if trimmed else pl[:7]).hex().upper()
            if full_hex != short_hex:
                print(f"Кодировка (DIAG_PSS_CODING): {short_hex} (полн.: {full_hex})")
            else:
                print(f"Кодировка (DIAG_PSS_CODING): {short_hex}")
        except Exception as e:
            print(f"Не удалось прочитать {CODING_FILE}: {e}")


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")

    arg = sys.argv[1] if len(sys.argv) > 1 else None
    try:
        candidates = find_pss_candidates(arg)
    except Exception as e:
        print(f"Ошибка: {e}")
        return 1

    if not candidates:
        print(f"Файл {TARGET_FILE} не найден.")
        print("Укажите путь к папке бэкапа (например, backup_5516) или перетащите её на .bat.")
        return 1

    results = []
    for p in candidates:
        try:
            code, flag, payload = parse_safe_code(p)
            results.append((p, code, flag, payload))
        except Exception as e:
            print(f"Ошибка чтения {p}: {e}")
            return 1

    primary_path, primary_code, primary_flag, primary_payload = results[0]
    print(f"Файл: {primary_path}")
    print(f"Данные (5 байт): {primary_payload.hex(' ')} (флаг={primary_flag})")
    print(f"PIN-код (SAFE): {primary_code}")

    if len(results) > 1:
        other_codes = {r[1] for r in results}
        if len(other_codes) == 1:
            print(f"Сверка копий (найдено {len(results)}): все совпадают ({primary_code})")
        else:
            print("ВНИМАНИЕ: значения в найденных копиях различаются:")
            for p, c, _, _ in results:
                print(f"  {p} -> {c}")

    print_extra_info(os.path.dirname(primary_path))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
