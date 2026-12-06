#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>

/* ===================== PINOS ===================== */
#define VAGA_001_PIN_TRIG 13
#define VAGA_001_PIN_ECHO 12
#define VAGA_001_LED_R 19
#define VAGA_001_LED_G 21
#define VAGA_001_LED_B 18

/* ===================== TEMPOS (ms) ===================== */
#define WIFI_RETRY_MS 10000
#define MQTT_RETRY_MS 5000

/* ===================== LIMITES SENSOR ===================== */
#define LIMITE_OCUPA 15.0f
#define LIMITE_LIBERA 20.0f
#define CONFIRMACOES 3

/* ===================== TASKS ===================== */
#define STACK_VAGA 3072
#define STACK_MQTT 10240
#define STACK_LEDS 2048

/* ===================== WIFI ===================== */
#define CANAL_WIFI 6

/* ===================== LEDS ===================== */
#define LED_PISCA_MS 400

/* ===================== MQTT BUFFERS ===================== */
#define TAM_TEXTO 150   // nome e codigo da reserva
#define MQTT_BUFFER 768 // buffer do PubSubClient
#define TAM_PAYLOAD 448 // payload publicado em /estado

/* ===================== TOPICOS ===================== */
const char *PREFIXO_TOPICO = "imd0904/4ec35993eff4332bd8d67944760213d/vagas";
const char *TOPICO_RESERVAS = "imd0904/4ec35993eff4332bd8d67944760213d/vagas/+/reserva";

/* ===================== REDE ===================== */
const char *ssid = "Wokwi-GUEST";
const char *password = "";
const char *mqtt_server = "test.mosquitto.org";
const int mqtt_port = 1883;
const char *clientId = "ESP32_IOT_PROJETO_4ec35993eff4332bd8d67944760213d";

WiFiClient espClient;
PubSubClient client(espClient);

/* ===================== STRUCTS ===================== */
struct Vaga
{
  uint8_t id;
  uint8_t pinTrig;
  uint8_t pinEcho;
  uint8_t pinLedR;
  uint8_t pinLedG;
  uint8_t pinLedB;

  bool ocupada;
  bool reservada;
  char nomeReservante[TAM_TEXTO];
  char codigoReserva[TAM_TEXTO];

  uint8_t confirmacoes;
};

// Pacote taskVagas -> taskMQTT
struct EventoVaga
{
  uint8_t id;
  bool ocupada;
};

/* ===================== TABELA DE VAGAS ===================== */
Vaga vagas[] = {
    {1, VAGA_001_PIN_TRIG, VAGA_001_PIN_ECHO,
     VAGA_001_LED_R, VAGA_001_LED_G, VAGA_001_LED_B,
     false, false, "", "", 0},
};

constexpr size_t N_VAGAS = sizeof(vagas) / sizeof(vagas[0]);

QueueHandle_t filaEventos;

/* ===================== PROTOTIPOS ===================== */
void callback(char *topic, byte *payload, unsigned int length);
float lerDistanciaCm(const Vaga &v);
void atualizarEstado(Vaga &v, float d);
void atualizarLeds();
Vaga *buscarVaga(uint8_t id);
bool ehDono(const Vaga &v, const char *nome, const char *codigo);
void publicarVaga(const Vaga &v);

/* ===================== HELPERS ===================== */

Vaga *buscarVaga(uint8_t id)
{
  for (auto &v : vagas)
    if (v.id == id)
      return &v;
  return nullptr;
}

bool ehDono(const Vaga &v, const char *nome, const char *codigo)
{
  return strcmp(nome, v.nomeReservante) == 0 && strcmp(codigo, v.codigoReserva) == 0;
}

/* ===================== MQTT ===================== */

void callback(char *topic, byte *payload, unsigned int length)
{
  // topico esperado: <prefixo>/<id>/reserva
  int id;
  char formato[96];
  snprintf(formato, sizeof(formato), "%s/%%d/reserva", PREFIXO_TOPICO);
  if (sscanf(topic, formato, &id) != 1)
    return;

  /*
    payload esperado: {
      "reservada":0|1,
      "nomeReservante":"string",
      "codigoReserva":"string"
    }
  */
  JsonDocument doc;
  if (deserializeJson(doc, payload, length))
    return;

  Vaga *v = buscarVaga(id);
  if (!v)
    return;

  const char *nome = doc["nomeReservante"] | "";
  const char *codigo = doc["codigoReserva"] | "";
  bool quer = (doc["reservada"] | 0) == 1;

  // vaga ja reservada: so o dono pode alterar ou cancelar
  if (v->reservada && !ehDono(*v, nome, codigo))
  {
    publicarVaga(*v); // devolve o estado real ao Node-RED
    return;
  }

  v->reservada = quer;
  strlcpy(v->nomeReservante, quer ? nome : "", sizeof(v->nomeReservante));
  strlcpy(v->codigoReserva, quer ? codigo : "", sizeof(v->codigoReserva));

  publicarVaga(*v); // confirma de volta
}

void publicarVaga(const Vaga &v)
{
  char topico[96];
  snprintf(topico, sizeof(topico), "%s/%d/estado", PREFIXO_TOPICO, v.id);

  JsonDocument doc;
  doc["ocupada"] = v.ocupada ? 1 : 0;
  doc["reservada"] = v.reservada ? 1 : 0;
  if (v.reservada)
  {
    doc["nome"] = v.nomeReservante;
    doc["codigo"] = v.codigoReserva;
  }

  char payload[TAM_PAYLOAD];
  size_t n = serializeJson(doc, payload, sizeof(payload));

  bool ok = client.publish(topico, (const uint8_t *)payload, n, true); // retain
  Serial.printf("[MQTT] %s -> %s (%s)\n", topico, payload, ok ? "ok" : "FALHOU");
}

void taskMQTT(void *pvParameters)
{
  uint32_t ultimaTentativaWiFi = 0;
  uint32_t ultimaTentativaMQTT = 0;

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password, CANAL_WIFI);
  Serial.println(F("[WiFi] Conectando..."));

  client.setBufferSize(MQTT_BUFFER);
  client.setServer(mqtt_server, mqtt_port);
  client.setCallback(callback);

  EventoVaga evento;

  for (;;)
  {
    if (WiFi.status() != WL_CONNECTED)
    {
      if (millis() - ultimaTentativaWiFi >= WIFI_RETRY_MS)
      {
        ultimaTentativaWiFi = millis();
        Serial.printf("[WiFi] Reconectando... status=%d\n", WiFi.status());
        WiFi.disconnect();
        WiFi.begin(ssid, password, CANAL_WIFI);
      }
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    if (!client.connected())
    {
      if (millis() - ultimaTentativaMQTT >= MQTT_RETRY_MS)
      {
        ultimaTentativaMQTT = millis();
        Serial.print(F("[MQTT] Conectando ao broker... "));
        if (client.connect(clientId))
        {
          Serial.println(F("conectado"));
          client.subscribe(TOPICO_RESERVAS);
          // Publica o estado atual de todas as vagas ao (re)conectar
          for (auto &v : vagas)
            publicarVaga(v);
        }
        else
        {
          Serial.printf("falha, rc=%d\n", client.state());
        }
      }
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    client.loop();

    if (xQueueReceive(filaEventos, &evento, pdMS_TO_TICKS(20)) == pdTRUE)
    {
      if (Vaga *v = buscarVaga(evento.id))
        publicarVaga(*v);
    }
  }
}

/* ===================== VAGAS ===================== */

float lerDistanciaCm(const Vaga &v)
{
  digitalWrite(v.pinTrig, LOW);
  delayMicroseconds(2);
  digitalWrite(v.pinTrig, HIGH);
  delayMicroseconds(10);
  digitalWrite(v.pinTrig, LOW);
  long us = pulseIn(v.pinEcho, HIGH, 30000); // timeout 30 ms
  return us == 0 ? NAN : us * 0.0343f / 2;
}

void atualizarEstado(Vaga &v, float d)
{
  bool novo = v.ocupada ? (d <= LIMITE_LIBERA) : (d < LIMITE_OCUPA);

  if (novo == v.ocupada)
  {
    v.confirmacoes = 0;
    return;
  }

  if (++v.confirmacoes >= CONFIRMACOES)
  {
    v.ocupada = novo;
    v.confirmacoes = 0;
    EventoVaga e{v.id, v.ocupada};
    xQueueSend(filaEventos, &e, 0); // taskMQTT é quem publica
  }
}

void atualizarLeds()
{
  bool fase = (millis() / LED_PISCA_MS) % 2; // alterna a cada 400 ms

  for (auto &v : vagas)
  {
    bool disponivel = !v.ocupada && !v.reservada;
    bool pisca = v.reservada && !v.ocupada;

    if (disponivel)
    {
      // Verde – vaga livre
      digitalWrite(v.pinLedR, LOW);
      digitalWrite(v.pinLedG, HIGH);
      digitalWrite(v.pinLedB, LOW);
    }
    else if (pisca)
    {
      // Vermelho piscando – reservada (não ocupada)
      digitalWrite(v.pinLedR, fase);
      digitalWrite(v.pinLedG, LOW);
      digitalWrite(v.pinLedB, LOW);
    }
    else
    {
      // Vermelho fixo – ocupada
      digitalWrite(v.pinLedR, HIGH);
      digitalWrite(v.pinLedG, LOW);
      digitalWrite(v.pinLedB, LOW);
    }
  }
}

void taskVagas(void *pvParameters)
{
  for (;;)
  {
    for (auto &v : vagas)
    {
      float d = lerDistanciaCm(v);
      if (!isnan(d))
        atualizarEstado(v, d);
      vTaskDelay(pdMS_TO_TICKS(60)); // evita eco cruzado
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

void taskLeds(void *pvParameters)
{
  for (;;)
  {
    atualizarLeds();
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void iniciarVagas()
{
  for (auto &v : vagas)
  {
    pinMode(v.pinTrig, OUTPUT);
    pinMode(v.pinEcho, INPUT);
    pinMode(v.pinLedR, OUTPUT);
    pinMode(v.pinLedG, OUTPUT);
    pinMode(v.pinLedB, OUTPUT);
  }
}

/* ===================== SETUP / LOOP ===================== */

void setup()
{
  Serial.begin(115200);
  Serial.println("Hello, ESP32!");

  iniciarVagas();

  filaEventos = xQueueCreate(N_VAGAS * 2, sizeof(EventoVaga));
  if (filaEventos == NULL)
  {
    Serial.println(F("[ERRO] Nao foi possivel criar a fila. Reinicie a placa."));
    while (true)
    {
      delay(1000);
    }
  }

  xTaskCreatePinnedToCore(taskMQTT, "taskMQTT", STACK_MQTT, NULL, 2, NULL, 0);
  xTaskCreatePinnedToCore(taskVagas, "taskVagas", STACK_VAGA, NULL, 1, NULL, 1);
  xTaskCreatePinnedToCore(taskLeds, "taskLeds", STACK_LEDS, NULL, 1, NULL, 1);
}

void loop()
{
  vTaskDelete(NULL);
}