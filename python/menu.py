import os
import shlex
import signal
import sys
import serial.tools.list_ports

from PySide6.QtCore import QEvent, Qt, QProcess, QProcessEnvironment, QTimer
from PySide6.QtGui import QTextCursor
from PySide6.QtWidgets import (
    QApplication,
    QButtonGroup,
    QCheckBox,
    QComboBox,
    QDoubleSpinBox,
    QFileDialog,
    QFormLayout,
    QFrame,
    QGridLayout,
    QGroupBox,
    QHBoxLayout,
    QLabel,
    QLineEdit,
    QMainWindow,
    QMessageBox,
    QPlainTextEdit,
    QPushButton,
    QScrollArea,
    QSizePolicy,
    QSpinBox,
    QVBoxLayout,
    QWidget,
)

# Vendor IDs típicos de microcontroladores y conversores USB-TTL
KNOWN_MCU_VIDS = {
    0x2E8A: "Raspberry Pi Pico",
    0x10C4: "CP210x",
    0x1A86: "CH340/CH9102",
    0x0403: "FTDI",
    0x067B: "Prolific",
    0x2341: "Arduino",
    0x2A03: "Arduino",
    0x303A: "ESP32",
    0x0483: "STM32",
    0x239A: "Adafruit",
    0x1B4F: "SparkFun",
    0x16C0: "Teensy/USB",
}

EXCLUDED_PORT_KEYWORDS = (
    "bluetooth",
    "rfcomm",
    "keyboard",
    "mouse",
    "hid",
    "intel amt",
    "modem",
)

STANDARD_BAUDRATES = [
    "9600",
    "19200",
    "38400",
    "57600",
    "115200",
    "230400",
    "460800",
    "921600",
    "1000000",
    "2000000",
]

SERIAL_SCRIPTS = {
    "usb_audio_streamer.py",
    "cochlear_plotter.py",
    "fft_plotter.py",
    "fft_audio_player.py",
    "fft_audio_recorder.py",
    "dual_audio_recorder.py",
    "estimulador_gui.py",
    "pico_pc_comparator.py",
    "pico_intelligibility_stoi.py",
}


def discover_serial_ports(include_all: bool = False) -> list[tuple[str, str, int]]:
    """Devuelve lista de (device, label, priority) filtrada por MCU/USB-TTL."""
    results = []
    for p in serial.tools.list_ports.comports():
        dev = p.device or ""
        desc = p.description or ""
        hwid = p.hwid or ""
        text_lower = f"{dev} {desc} {hwid}".lower()

        if not include_all:
            if any(kw in text_lower for kw in EXCLUDED_PORT_KEYWORDS):
                continue
            is_usb = (
                p.vid is not None
                or "usb" in hwid.lower()
                or dev.startswith(("/dev/ttyACM", "/dev/ttyUSB", "/dev/cu.usb"))
            )
            if not is_usb:
                continue

        vid_name = KNOWN_MCU_VIDS.get(p.vid) if p.vid is not None else None
        if vid_name and vid_name.lower() not in desc.lower():
            label_desc = f"{vid_name} ({desc})" if desc and desc.lower() != "n/a" else vid_name
        elif desc and desc.lower() != "n/a":
            label_desc = desc
        else:
            label_desc = "Puerto serial"

        # Priorizar Raspberry Pi Pico (0), otros MCU conocidos (1), resto (2)
        if p.vid == 0x2E8A:
            prio = 0
        elif p.vid in KNOWN_MCU_VIDS:
            prio = 1
        else:
            prio = 2

        results.append((dev, f"{dev} — {label_desc}", prio))

    results.sort(key=lambda item: (item[2], item[0]))
    return results


class FilePickerWidget(QWidget):
    """Campo de ruta + botón 'Examinar...' con QFileDialog (abrir o guardar)."""

    def __init__(
        self,
        default_text: str = "",
        placeholder: str = "",
        mode: str = "open",
        file_filter: str = "Todos (*)",
        base_dir: str = "",
        parent=None,
    ):
        super().__init__(parent)
        self.mode = mode
        self.file_filter = file_filter
        self.base_dir = base_dir

        layout = QHBoxLayout(self)
        layout.setContentsMargins(0, 0, 0, 0)
        layout.setSpacing(6)

        self.line_edit = QLineEdit(default_text)
        if placeholder:
            self.line_edit.setPlaceholderText(placeholder)

        self.browse_btn = QPushButton("Examinar...")
        self.browse_btn.setFixedWidth(92)
        self.browse_btn.clicked.connect(self._browse)

        layout.addWidget(self.line_edit, 1)
        layout.addWidget(self.browse_btn)

    def _browse(self):
        current = self.line_edit.text().strip()
        start_dir = (
            os.path.dirname(current)
            if current and os.path.isabs(current)
            else (self.base_dir or os.getcwd())
        )
        if self.mode == "save":
            initial = os.path.join(start_dir, os.path.basename(current)) if current else start_dir
            path, _ = QFileDialog.getSaveFileName(self, "Seleccionar archivo de salida", initial, self.file_filter)
        else:
            path, _ = QFileDialog.getOpenFileName(self, "Seleccionar archivo", start_dir, self.file_filter)
        if path:
            self.line_edit.setText(path)

    def text(self) -> str:
        return self.line_edit.text().strip()


class ScriptLauncherMenu(QMainWindow):
    def __init__(self):
        super().__init__()
        self.setWindowTitle("Menú de Scripts - Implante Coclear")
        self.resize(1120, 760)
        self.setMinimumSize(640, 520)

        self.base_dir = getattr(sys, "_MEIPASS", os.path.dirname(os.path.abspath(__file__)))
        self.scripts_dir = os.path.join(self.base_dir, "scripts")

        self.view_mode = "grid"
        self._last_layout_state = None
        self._prev_max_cols = 0
        self._prev_max_rows = 0
        self.cards: list[QGroupBox] = []
        self.running_procs: dict[str, tuple[QProcess, QPushButton]] = {}

        self._apply_global_theme()

        central = QWidget()
        central.setObjectName("centralRoot")
        self.setCentralWidget(central)
        root_layout = QVBoxLayout(central)
        root_layout.setContentsMargins(0, 0, 0, 0)
        root_layout.setSpacing(0)

        # 1. Navbar superior a ancho completo (sin margen superior ni lateral)
        root_layout.addWidget(self._build_navbar())

        # 2. Área scrollable responsive con tarjetas
        self.scroll_area = QScrollArea()
        self.scroll_area.setObjectName("cardsScroll")
        self.scroll_area.setWidgetResizable(True)
        self.scroll_area.setFrameShape(QFrame.Shape.NoFrame)
        self.scroll_area.viewport().installEventFilter(self)

        self.cards_container = QWidget()
        self.cards_container.setObjectName("cardsContainer")
        self.cards_grid = QGridLayout(self.cards_container)
        self.cards_grid.setSpacing(14)
        self.cards_grid.setContentsMargins(16, 16, 16, 16)
        self.scroll_area.setWidget(self.cards_container)
        root_layout.addWidget(self.scroll_area, 1)

        # 3. Consola integrada colapsable (a ancho completo al pie)
        root_layout.addWidget(self._build_console_panel())

        self.refresh_serial_ports()
        self.load_scripts()
        self.relayout_cards(force=True)

    def _apply_global_theme(self):
        self.setStyleSheet("""
            QMainWindow, #centralRoot, #cardsScroll, #cardsContainer {
                background-color: palette(window);
            }
            QScrollArea > QWidget > QWidget {
                background-color: palette(window);
            }
            #navbar {
                background-color: #4db6ac;
                border: none;
                border-bottom: 1px solid #35968d;
            }
            #consolePanel {
                background-color: palette(base);
                border: none;
                border-top: 1px solid #4db6ac;
            }
            QGroupBox {
                background-color: palette(base);
                border: 2px solid #4db6ac;
                border-radius: 6px;
                margin-top: 10px;
                padding-top: 10px;
            }
            QGroupBox::title {
                subcontrol-origin: margin;
                subcontrol-position: top left;
                left: 10px;
                padding: 0 4px;
            }
        """)

    # ------------------------------------------------------------------ Navbar
    def _build_navbar(self) -> QFrame:
        bar = QFrame()
        bar.setObjectName("navbar")
        layout = QHBoxLayout(bar)
        layout.setContentsMargins(16, 10, 16, 10)
        layout.setSpacing(10)

        # Puerto serial global
        layout.addWidget(QLabel("Puerto:"))
        self.port_combo = QComboBox()
        self.port_combo.setEditable(True)
        self.port_combo.setMinimumWidth(240)
        self.port_combo.setSizePolicy(QSizePolicy.Policy.Expanding, QSizePolicy.Policy.Fixed)
        self.port_combo.lineEdit().setPlaceholderText("Ej. /dev/ttyACM0 o COM3")
        layout.addWidget(self.port_combo, 2)

        self.btn_refresh_ports = QPushButton("Refrescar")
        self.btn_refresh_ports.clicked.connect(self.refresh_serial_ports)
        layout.addWidget(self.btn_refresh_ports)

        self.chk_all_ports = QCheckBox("Todos")
        self.chk_all_ports.setToolTip("Incluir también puertos no-USB / del sistema (ej. ttyS*)")
        self.chk_all_ports.toggled.connect(self.refresh_serial_ports)
        layout.addWidget(self.chk_all_ports)

        sep1 = QFrame()
        sep1.setFrameShape(QFrame.Shape.VLine)
        layout.addWidget(sep1)

        # Baudrate global
        layout.addWidget(QLabel("Baudrate:"))
        self.baud_combo = QComboBox()
        self.baud_combo.setEditable(True)
        self.baud_combo.addItems(STANDARD_BAUDRATES)
        self.baud_combo.setCurrentText("115200")
        self.baud_combo.setFixedWidth(105)
        layout.addWidget(self.baud_combo)

        sep2 = QFrame()
        sep2.setFrameShape(QFrame.Shape.VLine)
        layout.addWidget(sep2)

        # Selector Grid / Lista
        layout.addWidget(QLabel("Vista:"))
        self.btn_grid = QPushButton("Grid")
        self.btn_list = QPushButton("Lista")
        for btn in (self.btn_grid, self.btn_list):
            btn.setCheckable(True)
            btn.setFixedWidth(64)
        self.btn_grid.setChecked(True)

        self.view_group = QButtonGroup(self)
        self.view_group.setExclusive(True)
        self.view_group.addButton(self.btn_grid)
        self.view_group.addButton(self.btn_list)
        self.btn_grid.clicked.connect(lambda: self.set_view_mode("grid"))
        self.btn_list.clicked.connect(lambda: self.set_view_mode("list"))

        layout.addWidget(self.btn_grid)
        layout.addWidget(self.btn_list)

        return bar

    def refresh_serial_ports(self):
        prev_dev = self.get_selected_port()
        include_all = self.chk_all_ports.isChecked()
        ports = discover_serial_ports(include_all=include_all)

        self.port_combo.blockSignals(True)
        self.port_combo.clear()
        selected_idx = -1
        for i, (dev, label, _prio) in enumerate(ports):
            self.port_combo.addItem(label, userData=dev)
            if dev == prev_dev:
                selected_idx = i

        if selected_idx >= 0:
            self.port_combo.setCurrentIndex(selected_idx)
        elif ports:
            self.port_combo.setCurrentIndex(0)
        elif prev_dev:
            self.port_combo.setEditText(prev_dev)
        self.port_combo.blockSignals(False)

    def get_selected_port(self) -> str:
        idx = self.port_combo.currentIndex()
        text = self.port_combo.currentText().strip()
        if idx >= 0 and self.port_combo.itemText(idx) == text:
            data = self.port_combo.itemData(idx)
            if data:
                return str(data)
        return text.split(" — ")[0].strip()

    def get_selected_baudrate(self) -> str:
        raw = self.baud_combo.currentText().strip()
        return raw if raw.isdigit() else "115200"

    # --------------------------------------------------------------- Consola
    def _build_console_panel(self) -> QFrame:
        panel = QFrame()
        panel.setObjectName("consolePanel")
        vbox = QVBoxLayout(panel)
        vbox.setContentsMargins(14, 6, 14, 8)
        vbox.setSpacing(6)

        header = QHBoxLayout()
        self.btn_toggle_console = QPushButton("▶ Consola de salida")
        self.btn_toggle_console.setFlat(True)
        self.btn_toggle_console.clicked.connect(self.toggle_console)

        self.lbl_running = QLabel("En ejecución: 0")

        btn_clear = QPushButton("Limpiar")
        btn_clear.setFixedWidth(72)

        header.addWidget(self.btn_toggle_console)
        header.addStretch()
        header.addWidget(self.lbl_running)
        header.addWidget(btn_clear)
        vbox.addLayout(header)

        self.console = QPlainTextEdit()
        self.console.setReadOnly(True)
        self.console.setMaximumBlockCount(1000)
        self.console.setFixedHeight(150)
        self.console.setVisible(False)
        btn_clear.clicked.connect(self.console.clear)
        vbox.addWidget(self.console)

        return panel

    def toggle_console(self, force_show: bool | None = None):
        show = (not self.console.isVisible()) if force_show is None else force_show
        self.console.setVisible(show)
        self.btn_toggle_console.setText(("▼" if show else "▶") + " Consola de salida")

    def append_console(self, script_name: str, chunk: str):
        if not chunk:
            return
        # Manejar barras de estado con '\r' quedándonos con el último segmento no vacío
        parts = chunk.replace("\r\n", "\n").split("\n")
        for part in parts:
            if not part.strip():
                continue
            if "\r" in part:
                sub = [s for s in part.split("\r") if s.strip()]
                if not sub:
                    continue
                line = sub[-1]
            else:
                line = part
            self.console.appendPlainText(f"[{script_name}] {line}")
        self.console.moveCursor(QTextCursor.MoveOperation.End)

    # ------------------------------------------------------- Responsive Grid
    def set_view_mode(self, mode: str):
        if mode != self.view_mode:
            self.view_mode = mode
            self.relayout_cards(force=True)

    def showEvent(self, event):
        super().showEvent(event)
        QTimer.singleShot(0, lambda: self.relayout_cards(force=True))

    def eventFilter(self, obj, event):
        if obj is self.scroll_area.viewport() and event.type() == QEvent.Type.Resize:
            self.relayout_cards(force=False)
        return super().eventFilter(obj, event)

    def resizeEvent(self, event):
        super().resizeEvent(event)
        self.relayout_cards(force=False)

    def relayout_cards(self, force: bool = False):
        if not self.cards:
            return
        viewport_w = self.scroll_area.viewport().width()
        if viewport_w < 200:
            viewport_w = max(self.width() - 32, 400)
        cols = 1 if self.view_mode == "list" else max(1, viewport_w // 470)
        state = (self.view_mode, cols)
        if not force and state == self._last_layout_state:
            return
        self._last_layout_state = state

        while self.cards_grid.count():
            self.cards_grid.takeAt(0)

        for c in range(max(self._prev_max_cols, cols)):
            self.cards_grid.setColumnStretch(c, 0)
        total_rows = (len(self.cards) + cols - 1) // cols
        for r in range(max(self._prev_max_rows, total_rows + 1)):
            self.cards_grid.setRowStretch(r, 0)

        for idx, card in enumerate(self.cards):
            row = idx // cols
            col = idx % cols
            if self.view_mode == "list":
                card.setSizePolicy(QSizePolicy.Policy.Expanding, QSizePolicy.Policy.Maximum)
            else:
                card.setSizePolicy(QSizePolicy.Policy.Expanding, QSizePolicy.Policy.Preferred)
            self.cards_grid.addWidget(card, row, col)
            card.show()

        for c in range(cols):
            self.cards_grid.setColumnStretch(c, 1)
        self.cards_grid.setRowStretch(total_rows, 1)

        self._prev_max_cols = max(self._prev_max_cols, cols)
        self._prev_max_rows = max(self._prev_max_rows, total_rows + 1)

    # --------------------------------------------------------------- Tarjetas
    def load_scripts(self):
        if not os.path.exists(self.scripts_dir):
            QMessageBox.warning(self, "Error", f"No se encontró la carpeta: {self.scripts_dir}")
            return

        scripts = sorted(
            f for f in os.listdir(self.scripts_dir)
            if f.endswith(".py") and f != "__init__.py"
        )
        # Mostrar primero usb_audio_streamer.py y los más usados en orden claro
        priority = ["usb_audio_streamer.py", "estimulador_gui.py", "cochlear_plotter.py", "fft_plotter.py"]
        scripts.sort(key=lambda name: (priority.index(name) if name in priority else len(priority), name))

        for script_name in scripts:
            card = self.create_script_card(script_name)
            self.cards.append(card)

    def _style_action_btn(self, btn: QPushButton, running: bool):
        if running:
            btn.setText("Detener")
            btn.setStyleSheet("background-color: #c0392b; color: white;")
        else:
            btn.setText("Lanzar")
            btn.setStyleSheet("background-color: #27ae60; color: white;")

    def create_script_card(self, script_name: str) -> QGroupBox:
        title = f"{script_name}  [Serial]" if script_name in SERIAL_SCRIPTS else script_name
        group_box = QGroupBox(title)
        group_box.setMinimumWidth(440)

        card_vbox = QVBoxLayout(group_box)
        card_vbox.setSpacing(8)

        form_layout = QFormLayout()
        form_layout.setFieldGrowthPolicy(QFormLayout.FieldGrowthPolicy.ExpandingFieldsGrow)
        widgets: dict[str, QWidget] = {}

        wav_filter = "Audio WAV (*.wav);;Todos (*)"
        mp3_filter = "Audio MP3 (*.mp3);;Todos (*)"
        csv_filter = "CSV (*.csv);;Todos (*)"

        if script_name == "usb_audio_streamer.py":
            src_combo = QComboBox()
            src_combo.addItems(["Archivo WAV", "Tono puro (Hz)", "Barrido logarítmico", "Micrófono PC"])
            form_layout.addRow("Fuente:", src_combo)
            widgets["source_mode"] = src_combo

            wav_picker = FilePickerWidget(
                placeholder="Seleccionar archivo .wav...",
                mode="open",
                file_filter=wav_filter,
                base_dir=self.scripts_dir,
            )
            form_layout.addRow("Archivo WAV:", wav_picker)
            widgets["wav"] = wav_picker

            loop_chk = QCheckBox("Repetir en bucle (--loop)")
            form_layout.addRow("", loop_chk)
            widgets["loop"] = loop_chk

            tone_spin = QDoubleSpinBox()
            tone_spin.setRange(20.0, 7900.0)
            tone_spin.setValue(1000.0)
            tone_spin.setSingleStep(100.0)
            form_layout.addRow("Frecuencia (Hz):", tone_spin)
            widgets["tone"] = tone_spin

            f0_spin = QDoubleSpinBox()
            f0_spin.setRange(20.0, 7900.0)
            f0_spin.setValue(200.0)
            form_layout.addRow("Barrido F0 (Hz):", f0_spin)
            widgets["sweep_f0"] = f0_spin

            f1_spin = QDoubleSpinBox()
            f1_spin.setRange(20.0, 7900.0)
            f1_spin.setValue(7500.0)
            form_layout.addRow("Barrido F1 (Hz):", f1_spin)
            widgets["sweep_f1"] = f1_spin

            dur_spin = QDoubleSpinBox()
            dur_spin.setRange(0.5, 120.0)
            dur_spin.setValue(8.0)
            dur_spin.setSingleStep(1.0)
            form_layout.addRow("Duración barrido (s):", dur_spin)
            widgets["duration"] = dur_spin

            gain_spin = QDoubleSpinBox()
            gain_spin.setRange(0.1, 20.0)
            gain_spin.setValue(1.0)
            gain_spin.setSingleStep(0.25)
            form_layout.addRow("Ganancia:", gain_spin)
            widgets["gain"] = gain_spin

            play_chk = QCheckBox("Reproducir localmente (--play)")
            form_layout.addRow("", play_chk)
            widgets["play"] = play_chk

            def update_usb_source_rows(idx: int):
                form_layout.setRowVisible(wav_picker, idx == 0)
                form_layout.setRowVisible(loop_chk, idx == 0)
                form_layout.setRowVisible(tone_spin, idx == 1)
                form_layout.setRowVisible(f0_spin, idx == 2)
                form_layout.setRowVisible(f1_spin, idx == 2)
                form_layout.setRowVisible(dur_spin, idx == 2)

            src_combo.currentIndexChanged.connect(update_usb_source_rows)
            update_usb_source_rows(0)

        elif script_name in {
            "cochlear_plotter.py",
            "fft_plotter.py",
            "fft_audio_player.py",
            "fft_audio_recorder.py",
            "dual_audio_recorder.py",
        }:
            fs_combo = QComboBox()
            fs_combo.addItems(["8000", "16000", "32000", "64000"])
            fs_combo.setCurrentText("16000")
            form_layout.addRow("Frecuencia ADC (Hz):", fs_combo)
            widgets["fs"] = fs_combo

            if script_name in {"cochlear_plotter.py", "fft_plotter.py", "fft_audio_player.py", "dual_audio_recorder.py"}:
                gain_input = QDoubleSpinBox()
                gain_input.setRange(0.1, 100.0)
                gain_input.setValue(1.0)
                gain_input.setSingleStep(0.5)
                form_layout.addRow("Ganancia:", gain_input)
                widgets["gain"] = gain_input

            if script_name in {"cochlear_plotter.py", "fft_plotter.py"}:
                play_audio_input = QCheckBox("Escuchar salida de audio")
                form_layout.addRow("", play_audio_input)
                widgets["play_audio"] = play_audio_input

                auto_thresh_input = QSpinBox()
                auto_thresh_input.setRange(0, 1000)
                auto_thresh_input.setValue(0)
                form_layout.addRow("Auto-Threshold (frames):", auto_thresh_input)
                widgets["auto_threshold"] = auto_thresh_input

            if script_name in {"fft_plotter.py", "fft_audio_recorder.py", "dual_audio_recorder.py"}:
                cutoff_input = QDoubleSpinBox()
                cutoff_input.setRange(0.0, 8000.0)
                cutoff_input.setValue(7000.0)
                cutoff_input.setSingleStep(500.0)
                form_layout.addRow("Corte Pasa Bajos (Hz):", cutoff_input)
                widgets["cutoff"] = cutoff_input

            if script_name == "fft_audio_recorder.py":
                out_picker = FilePickerWidget(
                    default_text="grabacion.wav",
                    mode="save",
                    file_filter=wav_filter,
                    base_dir=self.scripts_dir,
                )
                form_layout.addRow("WAV salida:", out_picker)
                widgets["output"] = out_picker

            if script_name == "dual_audio_recorder.py":
                out_fft = FilePickerWidget(
                    default_text="grabacion_fft.wav",
                    mode="save",
                    file_filter=wav_filter,
                    base_dir=self.scripts_dir,
                )
                form_layout.addRow("Salida FFT:", out_fft)
                widgets["out_fft"] = out_fft

                out_voc = FilePickerWidget(
                    default_text="grabacion_vocoder.wav",
                    mode="save",
                    file_filter=wav_filter,
                    base_dir=self.scripts_dir,
                )
                form_layout.addRow("Salida Vocoder:", out_voc)
                widgets["out_vocoder"] = out_voc

        elif script_name == "estimulador_gui.py":
            info = QLabel("Utiliza el Puerto Serial y Baudrate de la barra superior.")
            info.setWordWrap(True)
            info.setStyleSheet("color: #7f8c8d; font-weight: normal;")
            form_layout.addRow(info)

        elif script_name == "pico_pc_comparator.py":
            dur = QDoubleSpinBox()
            dur.setRange(1.0, 120.0)
            dur.setValue(6.0)
            form_layout.addRow("Duración (s):", dur)
            widgets["duration"] = dur

            csv_picker = FilePickerWidget(
                placeholder="Opcional: guardar CSV...",
                mode="save",
                file_filter=csv_filter,
                base_dir=self.scripts_dir,
            )
            form_layout.addRow("Guardar CSV:", csv_picker)
            widgets["save_csv"] = csv_picker

            dev_spin = QSpinBox()
            dev_spin.setRange(-1, 64)
            dev_spin.setValue(-1)
            dev_spin.setSpecialValueText("Default del sistema")
            form_layout.addRow("Dispositivo Mic PC:", dev_spin)
            widgets["device"] = dev_spin

        elif script_name == "pico_intelligibility_stoi.py":
            dur = QDoubleSpinBox()
            dur.setRange(1.0, 120.0)
            dur.setValue(8.0)
            form_layout.addRow("Duración (s):", dur)
            widgets["duration"] = dur

            ref_picker = FilePickerWidget(
                placeholder="Opcional: WAV referencia PC...",
                mode="save",
                file_filter=wav_filter,
                base_dir=self.scripts_dir,
            )
            form_layout.addRow("WAV Referencia:", ref_picker)
            widgets["out_reference"] = ref_picker

            pico_picker = FilePickerWidget(
                placeholder="Opcional: WAV reconstruido Pico...",
                mode="save",
                file_filter=wav_filter,
                base_dir=self.scripts_dir,
            )
            form_layout.addRow("WAV Pico:", pico_picker)
            widgets["out_pico"] = pico_picker

            dev_spin = QSpinBox()
            dev_spin.setRange(-1, 64)
            dev_spin.setValue(-1)
            dev_spin.setSpecialValueText("Default del sistema")
            form_layout.addRow("Dispositivo Mic PC:", dev_spin)
            widgets["device"] = dev_spin

        elif script_name == "wav_to_mp3.py":
            in_wav = FilePickerWidget(
                default_text="grabacion.wav",
                mode="open",
                file_filter=wav_filter,
                base_dir=self.scripts_dir,
            )
            form_layout.addRow("WAV entrada:", in_wav)
            widgets["input"] = in_wav

            out_mp3 = FilePickerWidget(
                placeholder="Opcional (auto-generado)...",
                mode="save",
                file_filter=mp3_filter,
                base_dir=self.scripts_dir,
            )
            form_layout.addRow("MP3 salida:", out_mp3)
            widgets["output"] = out_mp3

            bitrate = QLineEdit("192k")
            form_layout.addRow("Bitrate:", bitrate)
            widgets["bitrate"] = bitrate

        else:
            args_input = QLineEdit()
            args_input.setPlaceholderText("Argumentos opcionales...")
            form_layout.addRow("Argumentos:", args_input)
            widgets["generic_args"] = args_input

        card_vbox.addLayout(form_layout)
        card_vbox.addStretch()

        btn = QPushButton()
        btn.setMinimumHeight(34)
        self._style_action_btn(btn, running=False)

        script_path = os.path.join(self.scripts_dir, script_name)
        btn.clicked.connect(
            lambda checked=False, p=script_path, w=widgets, s=script_name, b=btn: self.toggle_script(p, w, s, b)
        )
        card_vbox.addWidget(btn)

        # Guardar metadata para pruebas/inspección
        group_box._script_name = script_name
        group_box._widgets = widgets
        group_box._action_btn = btn
        return group_box

    # ---------------------------------------------------- Construcción de CLI
    def build_command_args(self, script_name: str, widgets: dict) -> list[str] | None:
        args: list[str] = []

        if script_name in SERIAL_SCRIPTS:
            port = self.get_selected_port()
            if not port:
                QMessageBox.warning(self, "Falta puerto serial", "Seleccioná o escribí un puerto serial en la barra superior.")
                return None
            args.extend([port, "--baudrate", self.get_selected_baudrate()])

        if script_name == "usb_audio_streamer.py":
            mode_idx = widgets["source_mode"].currentIndex()
            if mode_idx == 0:
                wav_path = widgets["wav"].text()
                if not wav_path:
                    QMessageBox.warning(self, "Falta archivo WAV", "Seleccioná un archivo .wav para transmitir.")
                    return None
                args.extend(["--wav", wav_path])
                if widgets["loop"].isChecked():
                    args.append("--loop")
            elif mode_idx == 1:
                args.extend(["--tone", str(widgets["tone"].value())])
            elif mode_idx == 2:
                args.extend([
                    "--sweep",
                    str(widgets["sweep_f0"].value()),
                    str(widgets["sweep_f1"].value()),
                    "--duration",
                    str(widgets["duration"].value()),
                ])
            else:
                args.append("--mic")

            args.extend(["--gain", str(widgets["gain"].value())])
            if widgets["play"].isChecked():
                args.append("--play")

        elif script_name in {
            "cochlear_plotter.py",
            "fft_plotter.py",
            "fft_audio_player.py",
            "fft_audio_recorder.py",
            "dual_audio_recorder.py",
        }:
            if "fs" in widgets:
                args.extend(["--fs", widgets["fs"].currentText()])
            if "gain" in widgets:
                args.extend(["--gain", str(widgets["gain"].value())])
            if "play_audio" in widgets and widgets["play_audio"].isChecked():
                args.append("--play-audio")
            if "auto_threshold" in widgets and widgets["auto_threshold"].value() > 0:
                args.extend(["--auto-threshold", str(widgets["auto_threshold"].value())])
            if "cutoff" in widgets:
                args.extend(["--cutoff", str(widgets["cutoff"].value())])
            if "output" in widgets and widgets["output"].text():
                args.extend(["--output", widgets["output"].text()])
            if "out_fft" in widgets and widgets["out_fft"].text():
                args.extend(["--out-fft", widgets["out_fft"].text()])
            if "out_vocoder" in widgets and widgets["out_vocoder"].text():
                args.extend(["--out-vocoder", widgets["out_vocoder"].text()])

        elif script_name == "pico_pc_comparator.py":
            args.extend(["--duration", str(widgets["duration"].value())])
            if widgets["save_csv"].text():
                args.extend(["--save-csv", widgets["save_csv"].text()])
            if widgets["device"].value() >= 0:
                args.extend(["--device", str(widgets["device"].value())])

        elif script_name == "pico_intelligibility_stoi.py":
            args.extend(["--duration", str(widgets["duration"].value())])
            if widgets["out_reference"].text():
                args.extend(["--out-reference", widgets["out_reference"].text()])
            if widgets["out_pico"].text():
                args.extend(["--out-pico", widgets["out_pico"].text()])
            if widgets["device"].value() >= 0:
                args.extend(["--device", str(widgets["device"].value())])

        elif script_name == "wav_to_mp3.py":
            in_val = widgets["input"].text()
            if not in_val:
                QMessageBox.warning(self, "Falta archivo WAV", "Seleccioná un archivo WAV de entrada.")
                return None
            args.append(in_val)
            if widgets["output"].text():
                args.extend(["--output", widgets["output"].text()])
            if widgets["bitrate"].text().strip():
                args.extend(["--bitrate", widgets["bitrate"].text().strip()])

        elif "generic_args" in widgets:
            raw = widgets["generic_args"].text().strip()
            if raw:
                args.extend(shlex.split(raw))

        return args

    # ---------------------------------------------------- Gestión de procesos
    def _update_running_label(self):
        self.lbl_running.setText(f"En ejecución: {len(self.running_procs)}")

    def toggle_script(self, script_path: str, widgets: dict, script_name: str, btn: QPushButton):
        if script_name in self.running_procs:
            self.stop_script(script_name)
            return

        if not os.path.exists(script_path):
            QMessageBox.critical(self, "Error", f"No se encontró el script:\n{script_path}")
            return

        cli_args = self.build_command_args(script_name, widgets)
        if cli_args is None:
            return

        proc = QProcess(self)
        is_frozen = getattr(sys, "frozen", False)
        work_dir = os.path.dirname(sys.executable) if is_frozen else os.path.dirname(script_path)
        proc.setWorkingDirectory(work_dir)
        proc.setProcessChannelMode(QProcess.ProcessChannelMode.MergedChannels)

        env = QProcessEnvironment.systemEnvironment()
        env.insert("PYTHONUNBUFFERED", "1")
        proc.setProcessEnvironment(env)

        proc.readyReadStandardOutput.connect(
            lambda s=script_name, p=proc: self._on_proc_output(s, p)
        )
        proc.finished.connect(
            lambda code, _status, s=script_name: self._on_proc_finished(s, code)
        )

        self.running_procs[script_name] = (proc, btn)
        self._style_action_btn(btn, running=True)
        self._update_running_label()

        self.append_console(script_name, f"Iniciando: {' '.join([script_name] + cli_args)}")
        launch_args = ["--run-script", script_path] + cli_args if is_frozen else [script_path] + cli_args
        proc.start(sys.executable, launch_args)

    def _on_proc_output(self, script_name: str, proc: QProcess):
        data = bytes(proc.readAllStandardOutput()).decode("utf-8", errors="replace")
        if data:
            if not self.console.isVisible():
                self.toggle_console(force_show=True)
            self.append_console(script_name, data)

    def _on_proc_finished(self, script_name: str, exit_code: int):
        entry = self.running_procs.pop(script_name, None)
        if entry:
            _proc, btn = entry
            self._style_action_btn(btn, running=False)
        self._update_running_label()
        self.append_console(script_name, f"Finalizado (código {exit_code}).")

    def stop_script(self, script_name: str):
        entry = self.running_procs.get(script_name)
        if not entry:
            return
        proc, _btn = entry
        if proc.state() == QProcess.ProcessState.NotRunning:
            return

        self.append_console(script_name, "Enviando señal de detención (SIGINT)...")
        pid = proc.processId()
        if pid and os.name != "nt":
            try:
                os.kill(pid, signal.SIGINT)
            except OSError:
                proc.terminate()
        else:
            proc.terminate()

        # Fallback por si el proceso no responde en 2 s
        QTimer.singleShot(2000, lambda p=proc: p.terminate() if p.state() != QProcess.ProcessState.NotRunning else None)

    def closeEvent(self, event):
        for script_name in list(self.running_procs.keys()):
            proc, _btn = self.running_procs[script_name]
            if proc.state() != QProcess.ProcessState.NotRunning:
                pid = proc.processId()
                if pid and os.name != "nt":
                    try:
                        os.kill(pid, signal.SIGINT)
                    except OSError:
                        proc.terminate()
                else:
                    proc.terminate()
                if not proc.waitForFinished(1500):
                    proc.kill()
        super().closeEvent(event)


if __name__ == "__main__":
    # Dispatcher para ejecutar scripts empaquetados cuando menu.py corre como binario PyInstaller
    if len(sys.argv) >= 3 and sys.argv[1] == "--run-script":
        import runpy

        target = sys.argv[2]
        sys.argv = [target] + sys.argv[3:]
        runpy.run_path(target, run_name="__main__")
        sys.exit(0)

    app = QApplication(sys.argv)
    app.setStyle("Fusion")

    window = ScriptLauncherMenu()
    window.show()

    sys.exit(app.exec())
