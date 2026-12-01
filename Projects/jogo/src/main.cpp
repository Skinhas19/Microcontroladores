#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

// =====================================
// CONFIGURACOES
// =====================================

#define MAX_PLAYERS 8
#define MIN_PLAYERS_TO_START 2
#define FINISH_LINE 200
#define BUTTON_PIN 0
#define ESPNOW_CHANNEL 1

#define SEND_INTERVAL 100
#define SPEED_INTERVAL 1000
#define DEBOUNCE_TIME 30
#define TIMEOUT_PLAYER 3000
#define LOBBY_WAIT_MS 3000
#define FINISHED_RESET_MS 6000 // Tempo exibindo o vencedor antes de voltar ao LOBBY (6s)

uint8_t broadcastAddress[] = {
    0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF
};

// =====================================
// ESTADOS DO JOGO
// =====================================

enum MatchState {
    STATE_LOBBY,
    STATE_RUNNING,
    STATE_FINISHED
};

uint32_t lobbyReadyStartTime = 0;
bool finalResultPrinted = false;
MatchState matchState = STATE_LOBBY;
uint32_t minPlayersReachedAt = 0;
bool minPlayersTimerActive = false;
const char* finishReason = "";
uint32_t finishedAt = 0;

// =====================================
// ESTRUTURA DA MENSAGEM
// =====================================

// Pacote enviado via ESP-NOW
typedef struct __attribute__((packed)) {
    uint8_t mac[6];           // Endereco MAC da placa que enviou
    uint8_t matchState;       // MatchState individual do jogador
    uint16_t sequence;        // Contador de mensagens enviadas para ordenamento
    uint32_t progress;        // Pontuacao atual da placa
    uint16_t clicksPerSecond; // Velocidade de cliques da placa
} PlayerUpdate;

struct RxPacket {
    uint8_t mac[6];
    PlayerUpdate payload;
};

struct PlayerSlot {
    bool activeSlot;
    bool withdrawn;         // Computado por perda de conexao durante a corrida
    uint8_t slotNumber;
    uint8_t mac[6];
    uint32_t progress;
    uint16_t clicksPerSecond;
    uint16_t sequence;
    uint32_t lastSeen;
    bool online;
};

PlayerSlot players[MAX_PLAYERS] = {};
int playerCount = 0;

uint8_t localMac[6] = {};
int localSlotIndex = -1;

// =====================================
// VARIAVEIS DO JOGO
// =====================================

uint32_t localProgress = 0;
uint16_t clickCount = 0;
uint16_t clicksPerSecond = 0;
uint16_t txSequence = 0;

uint32_t lastSend = 0;
uint32_t lastSpeedUpdate = 0;

// =====================================
// DEBOUNCE DO BOTAO
// =====================================

int lastRawState = HIGH;
int stableButtonState = HIGH;
uint32_t lastDebounceTime = 0;

// =====================================
// FILA DE RECEBIMENTO
// =====================================

QueueHandle_t rxQueue;

// =====================================
// PROTOTIPOS
// =====================================

void sendPlayerUpdate();
void resetMatchToLobby();

// =====================================
// FUNCOES AUXILIARES (RF04, RF05, RF06)
// =====================================

bool macEquals(const uint8_t *a, const uint8_t *b) {
    return memcmp(a, b, 6) == 0;
}

int findPlayerIndexByMac(const uint8_t *mac) {
    for (int i = 0; i < playerCount; i++) {
        if (players[i].activeSlot && macEquals(players[i].mac, mac)) {
            return i;
        }
    }
    return -1;
}

void rebuildSlotNumbers() {
    for (int i = 0; i < playerCount; i++) {
        players[i].slotNumber = i + 1;
    }
    localSlotIndex = findPlayerIndexByMac(localMac);
}

int registerPlayer(const uint8_t *mac) {
    if (matchState != STATE_LOBBY) {
        return -1;
    }

    if (playerCount >= MAX_PLAYERS) {
        return -1;
    }

    int idx = playerCount++;
    players[idx].activeSlot = true;
    players[idx].withdrawn = false;
    players[idx].slotNumber = idx + 1;
    memcpy(players[idx].mac, mac, 6);
    players[idx].progress = 0;
    players[idx].clicksPerSecond = 0;
    players[idx].sequence = 0;
    players[idx].lastSeen = millis();
    players[idx].online = true;

    Serial.printf(
        "Novo jogador registrado -> Jogador %d (%02X:%02X:%02X:%02X:%02X:%02X)\n",
        players[idx].slotNumber,
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
    );

    return idx;
}

// RF05: quantidade de participantes inscritos na partida
int countEnrolledPlayers() {
    int enrolled = 0;
    for (int i = 0; i < playerCount; i++) {
        if (players[i].activeSlot && !players[i].withdrawn) {
            enrolled++;
        }
    }
    return enrolled;
}

// RF06: avalia perda de conexao pelo TIMEOUT_PLAYER
void evaluateConnectionTimeouts(uint32_t now) {
    int i = 0;
    while (i < playerCount) {
        PlayerSlot &p = players[i];

        if (!p.activeSlot || p.withdrawn) {
            p.online = false;
            i++;
            continue;
        }

        bool timedOut = (now - p.lastSeen) > TIMEOUT_PLAYER;

        if (!timedOut) {
            p.online = true;
            i++;
            continue;
        }

        // Perda de conexao detectada
        p.online = false;
        p.clicksPerSecond = 0;

        if (matchState == STATE_LOBBY) {
            Serial.printf(
                "Desistencia por perda de conexao no LOBBY -> Jogador %d (%02X:%02X:%02X:%02X:%02X:%02X)\n",
                p.slotNumber,
                p.mac[0], p.mac[1], p.mac[2], p.mac[3], p.mac[4], p.mac[5]
            );

            for (int j = i; j < playerCount - 1; j++) {
                players[j] = players[j + 1];
            }
            playerCount--;
            memset(&players[playerCount], 0, sizeof(PlayerSlot));
            rebuildSlotNumbers();
        } else {
            // Durante a corrida: marca como desistente por perda de conexao
            p.withdrawn = true;
            Serial.printf(
                "Desistencia por perda de conexao na CORRIDA -> Jogador %d (%02X:%02X:%02X:%02X:%02X:%02X)\n",
                p.slotNumber,
                p.mac[0], p.mac[1], p.mac[2], p.mac[3], p.mac[4], p.mac[5]
            );
            i++;
        }
    }
}

int countOnlinePlayers(uint32_t now) {
    evaluateConnectionTimeouts(now);
    int onlineCount = 0;
    for (int i = 0; i < playerCount; i++) {
        if (players[i].activeSlot && !players[i].withdrawn && players[i].online) {
            onlineCount++;
        }
    }
    return onlineCount;
}

void printWinnerOnce() {
    if (finalResultPrinted) {
        return;
    }
    finalResultPrinted = true;

    int winnerIdx = -1;
    uint32_t bestProgress = 0;
    bool reachedFinishLine = false;

    // 1. Primeiro busca entre os jogadores que NAO desistiram, priorizando quem cruzou a linha de chegada
    for (int i = 0; i < playerCount; i++) {
        if (!players[i].activeSlot || players[i].withdrawn) {
            continue;
        }

        bool playerReached = (players[i].progress >= FINISH_LINE);

        if (winnerIdx < 0) {
            winnerIdx = i;
            bestProgress = players[i].progress;
            reachedFinishLine = playerReached;
        } else if (playerReached && !reachedFinishLine) {
            winnerIdx = i;
            bestProgress = players[i].progress;
            reachedFinishLine = true;
        } else if (playerReached == reachedFinishLine && players[i].progress > bestProgress) {
            winnerIdx = i;
            bestProgress = players[i].progress;
        }
    }

    // 2. Fallback: caso todos tenham desistido, avalia todos os slots ativos
    if (winnerIdx < 0) {
        for (int i = 0; i < playerCount; i++) {
            if (!players[i].activeSlot) {
                continue;
            }

            bool playerReached = (players[i].progress >= FINISH_LINE);

            if (winnerIdx < 0) {
                winnerIdx = i;
                bestProgress = players[i].progress;
                reachedFinishLine = playerReached;
            } else if (playerReached && !reachedFinishLine) {
                winnerIdx = i;
                bestProgress = players[i].progress;
                reachedFinishLine = true;
            } else if (playerReached == reachedFinishLine && players[i].progress > bestProgress) {
                winnerIdx = i;
                bestProgress = players[i].progress;
            }
        }
    }

    if (winnerIdx >= 0) {
        PlayerSlot &w = players[winnerIdx];
        Serial.printf(
            "UI|WINNER|%d|%02X:%02X|%lu|%d|%s\n",
            w.slotNumber,
            w.mac[4], w.mac[5],
            (unsigned long)w.progress,
            FINISH_LINE,
            finishReason
        );
    }

    Serial.println("\n=========================================");
    Serial.println("           CORRIDA ENCERRADA!            ");
    if (finishReason[0] != '\0') {
        Serial.printf("Motivo: %s\n", finishReason);
    }

    if (winnerIdx >= 0) {
        PlayerSlot &w = players[winnerIdx];
        if (w.progress >= FINISH_LINE) {
            Serial.printf(
                "VENCEDOR (CHEGADA): Jogador %d [%02X:%02X] com %lu/%d pontos!\n",
                w.slotNumber,
                w.mac[4], w.mac[5],
                (unsigned long)w.progress,
                FINISH_LINE
            );
        } else {
            Serial.printf(
                "VENCEDOR (MAIOR PONTUACAO): Jogador %d [%02X:%02X] com %lu/%d pontos!\n",
                w.slotNumber,
                w.mac[4], w.mac[5],
                (unsigned long)w.progress,
                FINISH_LINE
            );
        }
    } else {
        Serial.println("VENCEDOR: Nenhum participante ativo.");
    }
    Serial.println("=========================================\n");
}

void finishRace(const char* reason) {
    if (matchState == STATE_FINISHED) {
        return;
    }
    matchState = STATE_FINISHED;
    finishedAt = millis();
    clicksPerSecond = 0;
    clickCount = 0;
    finishReason = reason;

    printWinnerOnce();
}

// =====================================
// CALLBACK DE RECEBIMENTO (API ANTIGA)
// =====================================

void onDataReceive(const uint8_t *mac_addr, const uint8_t *data, int len) {
    if (mac_addr == nullptr || data == nullptr || len != sizeof(PlayerUpdate)) {
        return;
    }

    RxPacket item;
    memcpy(item.mac, mac_addr, 6);
    memcpy(&item.payload, data, sizeof(PlayerUpdate));

    if (macEquals(item.mac, localMac)) {
        return;
    }

    xQueueSend(rxQueue, &item, 0);
}

// =====================================
// INICIALIZACAO ESP-NOW
// =====================================

void setupESPNow() {
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    WiFi.macAddress(localMac);

    if (esp_now_init() != ESP_OK) {
        Serial.println("Erro ao iniciar ESP-NOW");
        while (true) delay(1000);
    }

    esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);

    esp_now_peer_info_t peerInfo = {};
    memcpy(peerInfo.peer_addr, broadcastAddress, 6);
    peerInfo.channel = ESPNOW_CHANNEL;
    peerInfo.ifidx = WIFI_IF_STA;
    peerInfo.encrypt = false;

    if (esp_now_add_peer(&peerInfo) != ESP_OK) {
        Serial.println("Erro ao adicionar peer");
        while (true) delay(1000);
    }

    if (esp_now_register_recv_cb(onDataReceive) != ESP_OK) {
        Serial.println("Erro ao registrar callback");
        while (true) delay(1000);
    }

    localSlotIndex = registerPlayer(localMac);

    Serial.printf(
        "ESP-NOW inicializado! MAC local: %02X:%02X:%02X:%02X:%02X:%02X\n",
        localMac[0], localMac[1], localMac[2], localMac[3], localMac[4], localMac[5]
    );
}

// =====================================
// LEITURA DO BOTAO E COMANDOS
// =====================================

void updateButton() {
    uint32_t now = millis();
    int reading = digitalRead(BUTTON_PIN);

    if (reading != lastRawState) {
        lastDebounceTime = now;
        lastRawState = reading;
    }

    if ((now - lastDebounceTime) > DEBOUNCE_TIME) {
        if (reading != stableButtonState) {
            stableButtonState = reading;

            if (stableButtonState == LOW && matchState == STATE_RUNNING && localProgress < FINISH_LINE) {
                localProgress++;
                clickCount++;
            }
        }
    }
}

// =====================================
// CALCULO DA VELOCIDADE
// =====================================

void updateSpeed() {
    uint32_t now = millis();

    if (now - lastSpeedUpdate >= SPEED_INTERVAL) {
        clicksPerSecond = (matchState == STATE_RUNNING) ? clickCount : 0;
        clickCount = 0;
        lastSpeedUpdate = now;
    }
}

// =====================================
// ENVIO DO ESTADO DO JOGADOR
// =====================================

void sendPlayerUpdate() {
    uint32_t now = millis();

    if (now - lastSend < SEND_INTERVAL) {
        return;
    }

    lastSend = now;

    PlayerUpdate packet;
    memcpy(packet.mac, localMac, 6);
    packet.matchState = (uint8_t)matchState;
    packet.sequence = txSequence++;
    packet.progress = localProgress;
    packet.clicksPerSecond = clicksPerSecond;

    esp_err_t result = esp_now_send(
        broadcastAddress,
        (uint8_t *)&packet,
        sizeof(packet)
    );

    if (result != ESP_OK) {
        Serial.println("Falha ao enviar mensagem");
    }

    if (localSlotIndex >= 0 && localSlotIndex < playerCount) {
        PlayerSlot &self = players[localSlotIndex];
        if (!self.withdrawn) {
            self.progress = localProgress;
            self.clicksPerSecond = clicksPerSecond;
            self.sequence = packet.sequence;
            self.lastSeen = now;
            self.online = true;
        }
    }
}

void resetMatchToLobby() {
    matchState = STATE_LOBBY;
    finalResultPrinted = false;
    finishReason = "";
    finishedAt = 0;

    localProgress = 0;
    clickCount = 0;
    clicksPerSecond = 0;
    minPlayersTimerActive = false;
    lobbyReadyStartTime = 0;
    lastSend = 0; // Forca envio imediato do novo estado LOBBY

    for (int i = 0; i < MAX_PLAYERS; i++) {
        players[i] = {};
    }
    playerCount = 0;
    localSlotIndex = registerPlayer(localMac);

    sendPlayerUpdate();

    Serial.println("\n[INFO] Nova partida iniciada! Voltando para o LOBBY...\n");
}

// =====================================
// PROCESSAMENTO DAS MENSAGENS
// =====================================

void processReceivedMessages() {
    RxPacket item;
    uint32_t now = millis();

    while (xQueueReceive(rxQueue, &item, 0) == pdTRUE) {
        now = millis();

        if (matchState == STATE_LOBBY && item.payload.matchState == STATE_FINISHED) {
            continue;
        }

        if (matchState == STATE_FINISHED &&
            item.payload.matchState == STATE_LOBBY &&
            item.payload.progress == 0 &&
            (now - finishedAt > 1000)) {
            resetMatchToLobby();
            continue;
        }

        int idx = findPlayerIndexByMac(item.mac);

        if (idx < 0) {
            if (matchState != STATE_LOBBY) {
                continue;
            }
            idx = registerPlayer(item.mac);
            if (idx < 0) {
                continue;
            }
        }

        PlayerSlot &player = players[idx];
        if (player.withdrawn) {
            continue;
        }

        bool isFreshLobbyReset = (item.payload.matchState == STATE_LOBBY && item.payload.progress == 0);

        if (!isFreshLobbyReset &&
            player.sequence > 0 &&
            (int16_t)(item.payload.sequence - player.sequence) <= 0 &&
            player.online) {
            continue;
        }

        player.progress = item.payload.progress;
        player.clicksPerSecond = item.payload.clicksPerSecond;
        player.sequence = item.payload.sequence;
        player.lastSeen = now;
        player.online = true;

        if (matchState == STATE_LOBBY && item.payload.matchState == STATE_RUNNING) {
            matchState = STATE_RUNNING;
            localProgress = 0;
            finalResultPrinted = false;
            clickCount = 0;
            clicksPerSecond = 0;
            Serial.println("\n>>> CORRIDA INICIADA! Novos jogadores bloqueados. <<<\n");
        } else if (matchState == STATE_RUNNING && item.payload.matchState == STATE_FINISHED) {
            finishRace("Encerrada na rede");
        }
    }
}

// =====================================
// CONTROLE DE ESTADO DA CORRIDA
// =====================================

void updateMatchState() {
    uint32_t now = millis();

    if (matchState == STATE_FINISHED) {
        if (finishedAt == 0) {
            finishedAt = now;
        }
        if ((now - finishedAt) >= FINISHED_RESET_MS) {
            resetMatchToLobby();
        }
        return;
    }

    int onlineCount = countOnlinePlayers(now);

    if (matchState == STATE_LOBBY) {
        if (onlineCount >= MIN_PLAYERS_TO_START) {
            if (!minPlayersTimerActive) {
                minPlayersTimerActive = true;
                minPlayersReachedAt = now;
            }

            if ((now - minPlayersReachedAt) >= LOBBY_WAIT_MS) {
                matchState = STATE_RUNNING;
                finalResultPrinted = false;
                localProgress = 0;
                clickCount = 0;
                clicksPerSecond = 0;
                finishReason = "";
                Serial.println("\n>>> CORRIDA INICIADA! Novos jogadores bloqueados. <<<\n");
            }
        } else {
            minPlayersTimerActive = false;
        }
    } else if (matchState == STATE_RUNNING) {
        // 1. Verifica se algum participante ativo atingiu a linha de chegada (200 pontos)
        for (int i = 0; i < playerCount; i++) {
            if (players[i].activeSlot &&
                !players[i].withdrawn &&
                players[i].progress >= FINISH_LINE) {
                finishRace("Linha de chegada alcancada (200 pontos)");
                break;
            }
        }

        // 2. Se ainda nao encerrou, verifica se caiu abaixo do minimo de jogadores ativos
        if (matchState == STATE_RUNNING && onlineCount < MIN_PLAYERS_TO_START) {
            finishRace("Menos de 2 jogadores ativos (desistencia / perda de conexao)");
        }
    }
}

// =====================================
// MONITORAMENTO DOS JOGADORES
// =====================================

void printStructuredUI() {
    if (matchState == STATE_FINISHED) {
        return;
    }

    static uint32_t lastPrint = 0;
    uint32_t now = millis();

    if (now - lastPrint < 250) {
        return;
    }
    lastPrint = now;

    int onlineCount = countOnlinePlayers(now);
    int enrolledCount = countEnrolledPlayers();

    const char* stateCode = (matchState == STATE_LOBBY) ? "LOBBY" : "RUNNING";

    Serial.printf(
        "UI|STATE|%s|ENROLLED|%d|ONLINE|%d|MIN|%d|GOAL|%d\n",
        stateCode,
        enrolledCount,
        onlineCount,
        MIN_PLAYERS_TO_START,
        FINISH_LINE
    );

    for (int i = 0; i < playerCount; i++) {
        PlayerSlot &p = players[i];
        const char* statusCode = p.withdrawn ? "WITHDRAWN" : (p.online ? "ONLINE" : "OFFLINE");
        Serial.printf(
            "UI|PLAYER|%d|%02X:%02X|%lu|%u|%s\n",
            p.slotNumber,
            p.mac[4], p.mac[5],
            (unsigned long)p.progress,
            p.clicksPerSecond,
            statusCode
        );
    }
}

// =====================================
// SETUP
// =====================================

void setup() {
    Serial.begin(115200);
    pinMode(BUTTON_PIN, INPUT_PULLUP);

    rxQueue = xQueueCreate(20, sizeof(RxPacket));
    if (rxQueue == nullptr) {
        Serial.println("Erro ao criar fila");
        while (true) delay(1000);
    }

    setupESPNow();
}

// =====================================
// LOOP PRINCIPAL
// =====================================

void loop() {
    updateButton();
    updateSpeed();
    processReceivedMessages();
    updateMatchState();
    sendPlayerUpdate();
    printStructuredUI();
}