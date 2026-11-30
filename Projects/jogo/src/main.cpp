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

#define BUTTON_PIN 0
#define ESPNOW_CHANNEL 1

#define SEND_INTERVAL 100
#define SPEED_INTERVAL 1000
#define DEBOUNCE_TIME 30
#define TIMEOUT_PLAYER 3000
#define LOBBY_WAIT_MS 3000

uint8_t broadcastAddress[] = {
    0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF
};

// =====================================
// ESTADOS DO JOGO
// =====================================

enum MatchState {
    STATE_LOBBY,
    STATE_RUNNING
};

MatchState matchState = STATE_LOBBY;
uint32_t minPlayersReachedAt = 0;
bool minPlayersTimerActive = false;

// =====================================
// ESTRUTURA DA MENSAGEM
// =====================================

typedef struct __attribute__((packed)) {
    uint8_t mac[6];
    uint8_t matchState;
    uint16_t sequence;
    uint32_t progress;
    uint16_t clicksPerSecond;
} PlayerUpdate;

struct RxPacket {
    uint8_t mac[6];
    PlayerUpdate payload;
};

struct PlayerSlot {
    bool activeSlot;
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
// FUNCOES AUXILIARES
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

int registerPlayer(const uint8_t *mac) {
    if (matchState != STATE_LOBBY) {
        return -1;
    }

    if (playerCount >= MAX_PLAYERS) {
        return -1;
    }

    int idx = playerCount++;
    players[idx].activeSlot = true;
    players[idx].slotNumber = idx + 1;
    memcpy(players[idx].mac, mac, 6);
    players[idx].progress = 0;
    players[idx].clicksPerSecond = 0;
    players[idx].sequence = 0;
    players[idx].lastSeen = millis();
    players[idx].online = true;

    Serial.printf(
        "Novo jogador descoberto -> Jogador %d (%02X:%02X:%02X:%02X:%02X:%02X)\n",
        players[idx].slotNumber,
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
    );

    return idx;
}

int countOnlinePlayers(uint32_t now) {
    int onlineCount = 0;
    for (int i = 0; i < playerCount; i++) {
        players[i].online = (now - players[i].lastSeen) <= TIMEOUT_PLAYER;
        if (players[i].online) {
            onlineCount++;
        }
    }
    return onlineCount;
}

// =====================================
// CALLBACK DE RECEBIMENTO (API ANTIGA)
// =====================================

void onDataReceive(
    const uint8_t *mac_addr,
    const uint8_t *data,
    int len
) {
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
// LEITURA DO BOTAO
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

            if (stableButtonState == LOW && matchState == STATE_RUNNING) {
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

    if (localSlotIndex >= 0) {
        PlayerSlot &self = players[localSlotIndex];
        self.progress = localProgress;
        self.clicksPerSecond = clicksPerSecond;
        self.sequence = packet.sequence;
        self.lastSeen = now;
        self.online = true;
    }

    lastSend = now;
}

// =====================================
// PROCESSAMENTO DAS MENSAGENS
// =====================================

void processReceivedMessages() {
    RxPacket item;
    uint32_t now = millis();

    while (xQueueReceive(rxQueue, &item, 0) == pdTRUE) {
        int idx = findPlayerIndexByMac(item.mac);

        if (idx < 0) {
            if (matchState == STATE_RUNNING) {
                continue;
            }
            idx = registerPlayer(item.mac);
            if (idx < 0) {
                continue;
            }
        }

        PlayerSlot &player = players[idx];

        if (player.sequence > 0 &&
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
            clickCount = 0;
            clicksPerSecond = 0;
            Serial.println("\n>>> CORRIDA INICIADA! Novos jogadores bloqueados. <<<\n");
        }
    }
}

// =====================================
// CONTROLE DE INICIO DA CORRIDA
// =====================================

void updateMatchState() {
    uint32_t now = millis();
    int onlineCount = countOnlinePlayers(now);

    if (matchState == STATE_LOBBY) {
        if (onlineCount >= MIN_PLAYERS_TO_START) {
            if (!minPlayersTimerActive) {
                minPlayersTimerActive = true;
                minPlayersReachedAt = now;
            }

            if ((now - minPlayersReachedAt) >= LOBBY_WAIT_MS) {
                matchState = STATE_RUNNING;
                localProgress = 0;
                clickCount = 0;
                clicksPerSecond = 0;
                Serial.println("\n>>> CORRIDA INICIADA! Novos jogadores bloqueados. <<<\n");
            }
        } else {
            minPlayersTimerActive = false;
        }
    }
}

// =====================================
// MONITORAMENTO DOS JOGADORES
// =====================================

void printPlayers() {
    static uint32_t lastPrint = 0;
    uint32_t now = millis();

    if (now - lastPrint < 1000) {
        return;
    }

    int onlineCount = countOnlinePlayers(now);

    Serial.println("\n===============================");
    Serial.printf(
        "Estado: %s | Jogadores ativos: %d (min: %d)\n",
        matchState == STATE_LOBBY ? "AGUARDANDO (LOBBY)" : "CORRIDA EM ANDAMENTO",
        onlineCount,
        MIN_PLAYERS_TO_START
    );

    for (int i = 0; i < playerCount; i++) {
        PlayerSlot &p = players[i];
        Serial.printf(
            "Jogador %d [%02X:%02X] | Progresso: %lu | Vel: %u/s | %s\n",
            p.slotNumber,
            p.mac[4], p.mac[5],
            (unsigned long)p.progress,
            p.clicksPerSecond,
            p.online ? "ONLINE" : "OFFLINE"
        );
    }

    Serial.println("===============================\n");
    lastPrint = now;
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
    printPlayers();
}