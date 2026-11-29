
#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

// =====================================
// CONFIGURACOES
// =====================================

#define PLAYER_ID 1       // Alterar para 2, 3, 4...
#define TOTAL_PLAYERS 4

#define BUTTON_PIN 0
#define ESPNOW_CHANNEL 1

#define SEND_INTERVAL 100
#define SPEED_INTERVAL 1000
#define DEBOUNCE_TIME 30
#define TIMEOUT_PLAYER 3000

// Endereco de broadcast
uint8_t broadcastAddress[] = {
    0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF
};

// =====================================
// ESTRUTURA DA MENSAGEM
// =====================================

typedef struct __attribute__((packed)) {
    uint8_t playerId;
    uint16_t sequence;
    uint32_t progress;
    uint16_t clicksPerSecond;
} PlayerUpdate;

// Estado armazenado de cada jogador
struct PlayerState {
    uint32_t progress;
    uint16_t clicksPerSecond;
    uint16_t sequence;
    uint32_t lastSeen;
    bool received;
};

PlayerState players[TOTAL_PLAYERS] = {};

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
// CALLBACK DE RECEBIMENTO
// =====================================

void onDataReceive(
    const uint8_t *mac,
    const uint8_t *data,
    int len
)
{
    if (len != sizeof(PlayerUpdate)) {
        return;
    }

    PlayerUpdate incoming;

    memcpy(&incoming, data, sizeof(incoming));

    if (incoming.playerId < 1 ||
        incoming.playerId > TOTAL_PLAYERS ||
        incoming.playerId == PLAYER_ID) {
        return;
    }

    xQueueSend(rxQueue, &incoming, 0);
}

// =====================================
// INICIALIZACAO ESP-NOW
// =====================================

void setupESPNow() {

    WiFi.mode(WIFI_STA);
    WiFi.disconnect();

    // Todos os dispositivos devem usar
    // o mesmo canal Wi-Fi.
    esp_wifi_set_channel(
        ESPNOW_CHANNEL,
        WIFI_SECOND_CHAN_NONE
    );

    if (esp_now_init() != ESP_OK) {
        Serial.println("Erro ao iniciar ESP-NOW");
        while (true) delay(1000);
    }

    // Registrar o endereco de broadcast
    esp_now_peer_info_t peerInfo = {};

    memcpy(
        peerInfo.peer_addr,
        broadcastAddress,
        6
    );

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

    Serial.println("ESP-NOW inicializado!");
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

            // Botao pressionado
            if (stableButtonState == LOW) {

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

        clicksPerSecond = clickCount;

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

    packet.playerId = PLAYER_ID;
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

    // Atualiza o estado do proprio jogador
    PlayerState &self = players[PLAYER_ID - 1];

    self.progress = localProgress;
    self.clicksPerSecond = clicksPerSecond;
    self.sequence = packet.sequence;
    self.lastSeen = now;
    self.received = true;

    lastSend = now;
}

// =====================================
// PROCESSAMENTO DAS MENSAGENS
// =====================================

void processReceivedMessages() {

    PlayerUpdate incoming;

    while (xQueueReceive(rxQueue, &incoming, 0) == pdTRUE) {

        PlayerState &player = players[incoming.playerId - 1];

        // Ignora mensagens antigas ou duplicadas
        if (player.received &&
            (int16_t)(incoming.sequence - player.sequence) <= 0) {
            continue;
        }

        player.progress = incoming.progress;
        player.clicksPerSecond = incoming.clicksPerSecond;
        player.sequence = incoming.sequence;
        player.lastSeen = millis();
        player.received = true;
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

    Serial.println("\n====== CORRIDA ======");

    for (int i = 0; i < TOTAL_PLAYERS; i++) {

        PlayerState &p = players[i];

        bool online = p.received &&
            (now - p.lastSeen <= TIMEOUT_PLAYER);

        Serial.printf(
            "Jogador %d | Progresso: %lu | Velocidade: %u cliques/s | %s\n",
            i + 1,
            (unsigned long)p.progress,
            p.clicksPerSecond,
            online ? "ONLINE" : "OFFLINE"
        );
    }

    Serial.println("=====================");

    lastPrint = now;
}

// =====================================
// SETUP
// =====================================

void setup() {

    Serial.begin(115200);

    pinMode(BUTTON_PIN, INPUT_PULLUP);

    rxQueue = xQueueCreate(20, sizeof(PlayerUpdate));

    if (rxQueue == nullptr) {
        Serial.println("Erro ao criar fila");
        while (true) delay(1000);
    }

    setupESPNow();

    Serial.printf(
        "Jogador %d conectado!\n",
        PLAYER_ID
    );
}

// =====================================
// LOOP PRINCIPAL
// =====================================

void loop() {

    updateButton();

    updateSpeed();

    sendPlayerUpdate();

    processReceivedMessages();

    printPlayers();
}
