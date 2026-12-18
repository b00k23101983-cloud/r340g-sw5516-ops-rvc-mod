#!/usr/bin/env python3
"""Графический интерфейс (Tkinter) для извлечения PIN-кода (SAFE) из бэкапа R340G."""

import os
import sys
import tkinter as tk
from tkinter import filedialog

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

from get_safe_code import (  # noqa: E402
    ATTEMPT_FILE,
    CODING_FILE,
    LOCK_FILE,
    find_pss_candidates,
    parse_safe_code,
    read_pss_payload,
)


def read_extra_details(pss_dir):
    """Возвращает строки со статусом блокировки, попытками и кодировкой."""
    lines = []

    lock_path = os.path.join(pss_dir, LOCK_FILE)
    if os.path.isfile(lock_path):
        try:
            pl = read_pss_payload(lock_path)
            if pl:
                state = "разблокирована" if pl[0] == 0 else f"заблокирована (код {pl[0]})"
                lines.append(f"Статус блокировки: {state} (байт: {pl[0]})")
        except Exception as e:
            lines.append(f"Статус блокировки: ошибка чтения ({e})")

    att_path = os.path.join(pss_dir, ATTEMPT_FILE)
    if os.path.isfile(att_path):
        try:
            pl = read_pss_payload(att_path)
            if pl:
                lines.append(f"Оставшиеся попытки ввода: {pl[0]}")
        except Exception as e:
            lines.append(f"Оставшиеся попытки: ошибка чтения ({e})")

    cod_path = os.path.join(pss_dir, CODING_FILE)
    if os.path.isfile(cod_path):
        try:
            pl = read_pss_payload(cod_path)
            short_hex = pl[:7].hex().upper()
            trimmed = pl.rstrip(b"\x00")
            full_hex = (trimmed if trimmed else pl[:7]).hex().upper()
            if full_hex != short_hex:
                lines.append(f"Кодировка (DIAG_PSS_CODING): {short_hex} (полн.: {full_hex})")
            else:
                lines.append(f"Кодировка (DIAG_PSS_CODING): {short_hex}")
        except Exception as e:
            lines.append(f"Кодировка: ошибка чтения ({e})")

    return lines


class SafeCodeApp:
    """Окно выбора файла/папки бэкапа и отображения PIN-кода (SAFE)."""

    def __init__(self, root, initial_path=None):
        self.root = root
        self.root.title("R340G — PIN-код (SAFE) из бэкапа")
        self.root.resizable(False, False)
        self.root.configure(bg="#f3f4f6")
        self._copy_after_id = None

        self.path_var = tk.StringVar(value="")
        self.code_var = tk.StringVar(value="----")
        self.copy_status_var = tk.StringVar(value="")
        self.details_var = tk.StringVar(value="Выберите файл .pss или папку бэкапа.")

        self._build_ui()
        self._center_window(500, 360)

        if initial_path:
            self.load_path(initial_path)
        else:
            default_backup = os.path.join(SCRIPT_DIR, "backup_5516")
            if os.path.isdir(default_backup):
                self.load_path(default_backup)

    def _center_window(self, width, height):
        self.root.update_idletasks()
        sw = self.root.winfo_screenwidth()
        sh = self.root.winfo_screenheight()
        x = max(0, (sw - width) // 2)
        y = max(0, (sh - height) // 2)
        self.root.geometry(f"{width}x{height}+{x}+{y}")

    def _build_ui(self):
        main = tk.Frame(self.root, bg="#f3f4f6", padx=16, pady=14)
        main.pack(fill="both", expand=True)

        # Секция выбора файла / папки бэкапа
        tk.Label(
            main,
            text="Источник бэкапа (папка или файл .pss):",
            bg="#f3f4f6",
            fg="#1f2937",
            font=("Segoe UI", 9, "bold"),
            anchor="w",
        ).pack(fill="x")

        self.path_entry = tk.Entry(
            main,
            textvariable=self.path_var,
            state="readonly",
            readonlybackground="#ffffff",
            fg="#111827",
            font=("Segoe UI", 9),
            relief="solid",
            bd=1,
        )
        self.path_entry.pack(fill="x", pady=(4, 8), ipady=3)

        btn_row = tk.Frame(main, bg="#f3f4f6")
        btn_row.pack(fill="x", pady=(0, 12))

        tk.Button(
            btn_row,
            text="Выбрать файл (.pss)...",
            command=self._choose_file,
            font=("Segoe UI", 9),
            padx=10,
            pady=4,
            cursor="hand2",
        ).pack(side="left", padx=(0, 8))

        tk.Button(
            btn_row,
            text="Выбрать папку бэкапа...",
            command=self._choose_folder,
            font=("Segoe UI", 9),
            padx=10,
            pady=4,
            cursor="hand2",
        ).pack(side="left")

        # Серое окошко с найденным паролем
        gray_box = tk.Frame(
            main,
            bg="#dcdfe4",
            highlightbackground="#9aa1ab",
            highlightthickness=1,
            padx=14,
            pady=10,
        )
        gray_box.pack(fill="x", pady=(0, 10))

        tk.Label(
            gray_box,
            text="Найденный PIN-код (SAFE):",
            bg="#dcdfe4",
            fg="#374151",
            font=("Segoe UI", 9, "bold"),
        ).pack(anchor="center")

        self.code_entry = tk.Entry(
            gray_box,
            textvariable=self.code_var,
            state="readonly",
            readonlybackground="#cfd4dc",
            fg="#111827",
            font=("Segoe UI", 28, "bold"),
            justify="center",
            relief="flat",
            width=8,
        )
        self.code_entry.pack(pady=(6, 8), ipady=2)

        copy_row = tk.Frame(gray_box, bg="#dcdfe4")
        copy_row.pack()

        self.copy_btn = tk.Button(
            copy_row,
            text="Копировать код",
            command=self._copy_code,
            state="disabled",
            font=("Segoe UI", 9),
            padx=12,
            pady=2,
            cursor="hand2",
        )
        self.copy_btn.pack(side="left")

        self.copy_status_lbl = tk.Label(
            copy_row,
            textvariable=self.copy_status_var,
            bg="#dcdfe4",
            fg="#065f46",
            font=("Segoe UI", 8, "bold"),
        )
        self.copy_status_lbl.pack(side="left", padx=(8, 0))

        # Секция подробностей
        self.details_lbl = tk.Label(
            main,
            textvariable=self.details_var,
            bg="#f3f4f6",
            fg="#374151",
            font=("Segoe UI", 8),
            justify="left",
            anchor="nw",
            wraplength=468,
        )
        self.details_lbl.pack(fill="both", expand=True)

    def _choose_file(self):
        init_dir = SCRIPT_DIR
        backup_pss1 = os.path.join(SCRIPT_DIR, "backup_5516", "pss1")
        if os.path.isdir(backup_pss1):
            init_dir = backup_pss1
        chosen = filedialog.askopenfilename(
            parent=self.root,
            title="Выберите файл V_EOL_PSS_SAFE_CODE_PASSWORD.pss",
            initialdir=init_dir,
            filetypes=[("PSS файлы", "*.pss"), ("Все файлы", "*.*")],
        )
        if chosen:
            self.load_path(chosen)

    def _choose_folder(self):
        chosen = filedialog.askdirectory(
            parent=self.root,
            title="Выберите папку бэкапа (например, backup_5516 или pss1)",
            initialdir=SCRIPT_DIR,
        )
        if chosen:
            self.load_path(chosen)

    def _set_error(self, message):
        self.code_var.set("----")
        self.copy_btn.configure(state="disabled")
        self.copy_status_var.set("")
        self.details_lbl.configure(fg="#b91c1c")
        self.details_var.set(message)

    def _copy_code(self):
        code = self.code_var.get()
        if not code or code == "----":
            return
        self.root.clipboard_clear()
        self.root.clipboard_append(code)
        self.root.update_idletasks()
        self.copy_status_var.set("Скопировано в буфер")
        if self._copy_after_id is not None:
            self.root.after_cancel(self._copy_after_id)
        self._copy_after_id = self.root.after(1500, lambda: self.copy_status_var.set(""))

    def load_path(self, path):
        norm_path = os.path.abspath(path)
        self.path_var.set(norm_path)
        self.copy_status_var.set("")

        try:
            candidates = find_pss_candidates(norm_path)
        except Exception as e:
            self._set_error(f"Ошибка: {e}")
            return

        if not candidates:
            self._set_error("Файл V_EOL_PSS_SAFE_CODE_PASSWORD.pss не найден в выбранном месте.")
            return

        results = []
        for p in candidates:
            try:
                code, flag, payload = parse_safe_code(p)
                results.append((p, code, flag, payload))
            except Exception as e:
                self._set_error(f"Ошибка разбора {os.path.basename(p)}: {e}")
                return

        primary_path, primary_code, primary_flag, primary_payload = results[0]
        self.code_var.set(primary_code)
        self.copy_btn.configure(state="normal")
        self.details_lbl.configure(fg="#374151")

        parent_name = os.path.basename(os.path.dirname(primary_path))
        file_disp = os.path.join(parent_name, os.path.basename(primary_path)) if parent_name else os.path.basename(primary_path)
        lines = [
            f"Файл: {file_disp} (данные: {primary_payload.hex(' ')}, флаг={primary_flag})",
        ]

        if len(results) > 1:
            unique_codes = {r[1] for r in results}
            if len(unique_codes) == 1:
                lines.append(f"Сверка копий pss1/pss2 (найдено {len(results)}): совпадают ({primary_code})")
            else:
                lines.append("ВНИМАНИЕ: значения в найденных копиях pss1/pss2 различаются!")

        lines.extend(read_extra_details(os.path.dirname(primary_path)))
        self.details_var.set("\n".join(lines))


def main():
    root = tk.Tk()
    initial = sys.argv[1] if len(sys.argv) > 1 else None
    SafeCodeApp(root, initial_path=initial)
    root.mainloop()


if __name__ == "__main__":
    main()
