import sys
import threading
import time
import pygame
import serial

PORT = "/dev/ttyUSB0"          # Altere para sua porta (ex: COM4 ou /dev/ttyUSB0)
BAUD = 115200
DEFAULT_GOAL = 200

WIDTH, HEIGHT = 980, 540
FPS = 30

COLORS = [
    (56, 189, 248),   # Azul
    (248, 113, 113),  # Vermelho
    (74, 222, 128),   # Verde
    (250, 204, 21),   # Amarelo
    (192, 132, 252),  # Roxo
    (251, 146, 60),   # Laranja
    (45, 212, 191),   # Ciano
    (244, 114, 182),  # Rosa
]


class SharedState:
    def __init__(self):
        self.lock = threading.Lock()
        self.state = "LOBBY"
        self.enrolled = 0
        self.online = 0
        self.min_players = 2
        self.goal = DEFAULT_GOAL
        self.players = {}      # slot -> dict
        self.winner = None     # dict when finished
        self.connected = False
        self.error = None


def serial_reader_thread(port: str, baud: int, shared: SharedState):
    while True:
        try:
            with serial.Serial(port, baud, timeout=0.2) as ser:
                with shared.lock:
                    shared.connected = True
                    shared.error = None

                time.sleep(0.5)
                while True:
                    raw = ser.readline()
                    if not raw:
                        continue

                    line = raw.decode("utf-8", errors="ignore").strip()
                    if not line.startswith("UI|"):
                        continue

                    parts = line.split("|")
                    kind = parts[1] if len(parts) > 1 else ""

                    with shared.lock:
                        if kind == "STATE" and len(parts) >= 11:
                            new_state = parts[2]
                            if new_state == "LOBBY":
                                shared.winner = None
                                if shared.state == "FINISHED":
                                    shared.players.clear()

                            shared.state = new_state
                            shared.enrolled = int(parts[4])
                            shared.online = int(parts[6])
                            shared.min_players = int(parts[8])
                            shared.goal = max(1, int(parts[10]))

                        elif kind == "PLAYER" and len(parts) >= 7:
                            slot = int(parts[2])
                            mac = parts[3]
                            progress = int(parts[4])
                            cps = int(parts[5])
                            status = parts[6]

                            prev = shared.players.get(slot, {})
                            shared.players[slot] = {
                                "slot": slot,
                                "mac": mac,
                                "progress": progress,
                                "visual_progress": prev.get("visual_progress", float(progress)),
                                "cps": cps,
                                "status": status,
                            }

                        elif kind == "WINNER" and len(parts) >= 7:
                            slot = int(parts[2])
                            mac = parts[3]
                            progress = int(parts[4])
                            goal = max(1, int(parts[5]))
                            reason = "|".join(parts[6:])
                            shared.state = "FINISHED"
                            shared.winner = {
                                "slot": slot,
                                "mac": mac,
                                "progress": progress,
                                "goal": goal,
                                "reason": reason,
                            }

        except Exception as exc:
            with shared.lock:
                shared.connected = False
                shared.error = str(exc)
            time.sleep(1.5)


def draw_car(surface, x: int, y: int, color: tuple, label: str, withdrawn: bool, font_sm):
    car_w, car_h = 54, 28
    body_color = (100, 105, 115) if withdrawn else color
    outline = (226, 232, 240) if not withdrawn else (148, 163, 184)

    # Corpo do carrinho
    rect = pygame.Rect(x, y, car_w, car_h)
    pygame.draw.rect(surface, body_color, rect, border_radius=6)
    pygame.draw.rect(surface, outline, rect, width=2, border_radius=6)

    # Cabine / para-brisa
    cabin = pygame.Rect(x + 12, y + 5, 22, car_h - 10)
    pygame.draw.rect(surface, (241, 245, 249), cabin, border_radius=3)

    # Rodas
    wheel_color = (15, 23, 42)
    pygame.draw.rect(surface, wheel_color, (x + 7, y - 3, 11, 4), border_radius=1)
    pygame.draw.rect(surface, wheel_color, (x + car_w - 18, y - 3, 11, 4), border_radius=1)
    pygame.draw.rect(surface, wheel_color, (x + 7, y + car_h - 1, 11, 4), border_radius=1)
    pygame.draw.rect(surface, wheel_color, (x + car_w - 18, y + car_h - 1, 11, 4), border_radius=1)

    # Etiqueta do jogador
    txt = font_sm.render(label, True, (15, 23, 42))
    surface.blit(txt, (x + 15, y + 6))


def main():
    port = sys.argv[1] if len(sys.argv) > 1 else PORT

    pygame.init()
    screen = pygame.display.set_mode((WIDTH, HEIGHT))
    pygame.display.set_caption("ESP32 ESP-NOW Race - Pista e Carrinhos")
    clock = pygame.time.Clock()

    font_title = pygame.font.SysFont("consolas", 22, bold=True)
    font_info = pygame.font.SysFont("consolas", 15, bold=True)
    font_sm = pygame.font.SysFont("consolas", 13, bold=True)

    shared = SharedState()
    t = threading.Thread(target=serial_reader_thread, args=(port, BAUD, shared), daemon=True)
    t.start()

    running = True
    while running:
        for event in pygame.event.get():
            if event.type == pygame.QUIT:
                running = False

        with shared.lock:
            state = shared.state
            enrolled = shared.enrolled
            online = shared.online
            min_players = shared.min_players
            goal = shared.goal
            winner = dict(shared.winner) if shared.winner else None
            connected = shared.connected
            error = shared.error
            players_snapshot = [dict(p) for p in shared.players.values()]

        # Suaviza o movimento visual dos carrinhos sem alterar os pontos reais
        for p in players_snapshot:
            slot = p["slot"]
            target = float(min(p["progress"], goal))
            curr = p["visual_progress"]
            if state != "FINISHED":
                p["visual_progress"] = curr + (target - curr) * 0.25
            else:
                p["visual_progress"] = target

            with shared.lock:
                if slot in shared.players:
                    shared.players[slot]["visual_progress"] = p["visual_progress"]

        players_snapshot.sort(key=lambda item: item["slot"])

        # Fundo
        screen.fill((15, 23, 42))

        # Cabeçalho
        pygame.draw.rect(screen, (30, 41, 59), (0, 0, WIDTH, 76))
        title = font_title.render("CORRIDA ESP-NOW - PISTA AO VIVO", True, (248, 250, 252))
        screen.blit(title, (20, 12))

        conn_txt = f"Porta {port}: {'CONECTADO' if connected else 'AGUARDANDO PORTA...'}"
        conn_color = (74, 222, 128) if connected else (250, 204, 21)
        screen.blit(font_sm.render(conn_txt, True, conn_color), (20, 44))

        hud = (
            f"Estado: {state}   |   Inscritos: {enrolled}   |   "
            f"Online: {online} (min: {min_players})   |   Chegada: {goal} pts"
        )
        screen.blit(font_info.render(hud, True, (226, 232, 240)), (320, 28))

        if error and not connected:
            err_surf = font_sm.render(f"Aviso Serial: {error}", True, (248, 113, 113))
            screen.blit(err_surf, (320, 50))

        # Área da pista
        track_left = 110
        track_right = WIDTH - 95
        track_width = max(100, track_right - track_left)
        track_top = 95
        track_bottom = HEIGHT - 75
        track_height = max(120, track_bottom - track_top)

        pygame.draw.rect(
            screen,
            (30, 41, 59),
            (track_left - 15, track_top - 10, track_width + 65, track_height + 20),
            border_radius=12,
        )

        # Linha de largada e linha de chegada
        pygame.draw.line(screen, (148, 163, 184), (track_left, track_top), (track_left, track_bottom), 3)
        pygame.draw.line(screen, (250, 204, 21), (track_right, track_top), (track_right, track_bottom), 4)
        screen.blit(font_sm.render("LARGADA", True, (148, 163, 184)), (track_left - 24, track_top - 28))
        screen.blit(font_sm.render(f"CHEGADA ({goal})", True, (250, 204, 21)), (track_right - 40, track_top - 28))

        num_slots = max(1, len(players_snapshot))
        lane_h = track_height / num_slots

        if not players_snapshot:
            msg = font_info.render("Aguardando jogadores conectarem na pista...", True, (148, 163, 184))
            screen.blit(msg, (track_left + 40, track_top + track_height // 2 - 10))
        else:
            for idx, p in enumerate(players_snapshot):
                lane_y = track_top + idx * lane_h
                # Faixa divisória da pista
                if idx > 0:
                    pygame.draw.line(
                        screen,
                        (51, 65, 85),
                        (track_left - 10, int(lane_y)),
                        (track_right + 25, int(lane_y)),
                        1,
                    )

                color = COLORS[(p["slot"] - 1) % len(COLORS)]
                withdrawn = p["status"] == "WITHDRAWN"

                # Info à esquerda da pista
                lbl_left = font_sm.render(f"J{p['slot']} [{p['mac']}]", True, color if not withdrawn else (148, 163, 184))
                screen.blit(lbl_left, (12, int(lane_y + lane_h / 2 - 16)))

                status_lbl = "DESISTIU" if withdrawn else p["status"]
                lbl_stat = font_sm.render(f"{p['progress']}/{goal} ({p['cps']}/s)", True, (203, 213, 225))
                screen.blit(lbl_stat, (12, int(lane_y + lane_h / 2 + 2)))

                # Posição horizontal do carrinho
                ratio = max(0.0, min(1.0, p["visual_progress"] / float(goal)))
                car_x = int(track_left + ratio * (track_width - 54))
                car_y = int(lane_y + (lane_h - 28) / 2)

                draw_car(screen, car_x, car_y, color, f"J{p['slot']}", withdrawn, font_sm)

                if withdrawn:
                    w_txt = font_sm.render(status_lbl, True, (248, 113, 113))
                    screen.blit(w_txt, (min(car_x + 62, track_right - 70), car_y + 6))

        # Banner único quando a corrida encerra
        if winner:
            banner_rect = pygame.Rect(140, HEIGHT // 2 - 65, WIDTH - 280, 130)
            pygame.draw.rect(screen, (15, 23, 42), banner_rect, border_radius=12)
            pygame.draw.rect(screen, (250, 204, 21), banner_rect, width=3, border_radius=12)

            win_line1 = font_title.render(
                f"VENCEDOR: Jogador {winner['slot']} [{winner['mac']}] - {winner['progress']}/{winner['goal']} pts",
                True,
                (74, 222, 128),
            )
            win_line2 = font_sm.render(f"Encerramento: {winner['reason']}", True, (226, 232, 240))
            win_line3 = font_sm.render("Corrida encerrada. Feche a janela para sair.", True, (148, 163, 184))

            screen.blit(win_line1, (banner_rect.x + 22, banner_rect.y + 20))
            screen.blit(win_line2, (banner_rect.x + 22, banner_rect.y + 58))
            screen.blit(win_line3, (banner_rect.x + 22, banner_rect.y + 88))

        pygame.display.flip()
        clock.tick(FPS)

    pygame.quit()


if __name__ == "__main__":
    main()