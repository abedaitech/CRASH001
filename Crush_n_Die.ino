/*
 * CRUSH'N DIE CHALLENGE - ESP32 Firmware
 * WebSocket-Driven, Non-Blocking Architecture
 * 
 * GPIO:
 *   - Sensor A (Goal A -> P2 Scores) : GPIO 34 (INPUT - external pull-up required)
 *   - Sensor B (Goal B -> P1 Scores) : GPIO 35 (INPUT - external pull-up required)
 *   - Onboard LED                     : GPIO 2 (Debug)
 */

#include <WiFi.h>
// --- REMOVED: #include <WebServer.h> ---
#include <ESPAsyncWebServer.h>  // UPDATED: Asynchronous HTTP Server (Matches ABEDILOOP)
#include <WebSocketsServer.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <Ticker.h>

// --------------------------- PIN DEFINITIONS ---------------------------
#define SENSOR_A_PIN 34
#define SENSOR_B_PIN 35
#define LED_PIN      2

// --------------------------- GAME CONSTANTS ---------------------------
const unsigned long MATCH_DURATION_MS = 10 * 60 * 1000UL; // 10 minutes
const int MAX_CSV_RECORDS = 50;
const char* FILENAME_CSV = "/results.csv";

// --------------------------- GLOBAL STATE ---------------------------
enum GameState {
  STATE_IDLE,
  STATE_REGISTERING,
  STATE_READY,
  STATE_COUNTDOWN,
  STATE_PLAYING,
  STATE_PAUSED,
  STATE_GOAL_SCORED,
  STATE_GAME_OVER,
  STATE_PENALTY_SHOOTOUT
};

GameState gameState = STATE_IDLE;

struct Player {
  String name;
  int goals = 0;
  int fouls = 0;
  bool loggedIn = false;
};

Player player1, player2;
int player1_penalty_goals = 0;
int player2_penalty_goals = 0;
int penalty_turn = 0;          // 0 = P1, 1 = P2
int penalty_attempts_p1 = 0;
int penalty_attempts_p2 = 0;
bool is_penalty_sudden_death = false;

unsigned long matchStartTime = 0;
unsigned long goalFlashStartTime = 0;
unsigned long countdownStartTime = 0;
unsigned long gameOverStartTime = 0;
unsigned long penaltyTurnStartTime = 0;
String winnerName = "";
bool matchEnded = false;

Preferences preferences;
// --- UPDATED: WebServer to AsyncWebServer ---
AsyncWebServer server(80);
WebSocketsServer webSocket(81, "/ws"); // UPDATED: Path set to /ws to match ABEDILOOP

// --------------------------- LITTLEFS & CSV HANDLING ---------------------------
bool initLittleFS() {
  if (!LittleFS.begin(true)) {
    Serial.println("LittleFS Mount Failed");
    return false;
  }
  return true;
}

int getMatchCount() {
  preferences.begin("crush", false);
  int count = preferences.getInt("matchCount", 0);
  preferences.end();
  return count;
}

void setMatchCount(int count) {
  preferences.begin("crush", false);
  preferences.putInt("matchCount", count);
  preferences.end();
}

void appendCSV(const String& line) {
  File file = LittleFS.open(FILENAME_CSV, FILE_APPEND);
  if (!file) {
    file = LittleFS.open(FILENAME_CSV, FILE_WRITE);
    if (file) {
      file.println("Match ID,Date,Time,Player 1,Player 2,Goals P1,Goals P2,Fouls P1,Fouls P2,Winner,Duration(sec),Timestamp");
      file.close();
      file = LittleFS.open(FILENAME_CSV, FILE_APPEND);
    }
  }
  if (file) {
    file.println(line);
    file.close();
    // Trim to max records
    File fileR = LittleFS.open(FILENAME_CSV, FILE_READ);
    if (fileR) {
      String content = fileR.readString();
      fileR.close();
      int lines = 0;
      for (char c : content) if (c == '\n') lines++;
      if (lines > MAX_CSV_RECORDS + 1) {
        int firstNewline = content.indexOf('\n');
        if (firstNewline != -1) {
          content = content.substring(firstNewline + 1);
          File fileW = LittleFS.open(FILENAME_CSV, FILE_WRITE);
          if (fileW) {
            fileW.print(content);
            fileW.close();
          }
        }
      }
    }
  }
}

void saveMatchResult() {
  unsigned long duration = (matchStartTime > 0) ? (millis() - matchStartTime) / 1000 : 0;
  String winnerStr = (winnerName == "" || winnerName == "DRAW") ? "DRAW" : winnerName;
  int matchId = getMatchCount() + 1;
  setMatchCount(matchId);
  String line = String(matchId) + "," +
                String(millis()/1000) + "," + 
                player1.name + "," + player2.name + "," +
                String(player1.goals) + "," + String(player2.goals) + "," +
                String(player1.fouls) + "," + String(player2.fouls) + "," +
                winnerStr + "," + String(duration) + "," + String(millis());
  appendCSV(line);
}

// --------------------------- WEBSOCKET BROADCASTS ---------------------------
void broadcastEvent(const String& event, const String& extraKey = "", const String& extraValue = "") {
  StaticJsonDocument<128> doc;
  doc["event"] = event;
  if (extraKey.length() > 0) doc[extraKey] = extraValue;
  String output;
  serializeJson(doc, output);
  webSocket.broadcastTXT(output);
}

void broadcastState() {
  StaticJsonDocument<512> doc;
  doc["type"] = "state";
  doc["phase"] = String(gameState);
  doc["player1"]["name"] = player1.name;
  doc["player1"]["goals"] = player1.goals;
  doc["player1"]["fouls"] = player1.fouls;
  doc["player2"]["name"] = player2.name;
  doc["player2"]["goals"] = player2.goals;
  doc["player2"]["fouls"] = player2.fouls;
  
  long remaining = 0;
  if (gameState == STATE_PLAYING || gameState == STATE_PAUSED || gameState == STATE_GOAL_SCORED) {
    unsigned long elapsed = millis() - matchStartTime;
    remaining = (MATCH_DURATION_MS > elapsed) ? (MATCH_DURATION_MS - elapsed) / 1000 : 0;
  } else if (gameState == STATE_COUNTDOWN) {
    remaining = 3 - (millis() - countdownStartTime) / 1000;
    if (remaining < 0) remaining = 0;
  }
  doc["timer"] = remaining;
  doc["winner"] = winnerName;
  doc["matchEnded"] = matchEnded;

  String output;
  serializeJson(doc, output);
  webSocket.broadcastTXT(output);
}

// --------------------------- WEBSOCKET EVENT HANDLER (UNCHANGED LOGIC) ---------------------------
void handleWebSocketEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  if (type == WStype_TEXT) {
    String message = String((char*)payload);
    StaticJsonDocument<256> doc;
    DeserializationError err = deserializeJson(doc, message);
    if (err) return;

    String msgType = doc["type"];
    
    if (msgType == "login") {
      String name = doc["playerName"];
      if (!player1.loggedIn) {
        player1.name = name;
        player1.loggedIn = true;
        gameState = STATE_REGISTERING;
        broadcastEvent("login_success", "player", "1");
        if (player2.loggedIn) {
          gameState = STATE_READY;
          broadcastState();
          broadcastEvent("players_ready");
        }
      } else if (!player2.loggedIn) {
        player2.name = name;
        player2.loggedIn = true;
        gameState = STATE_READY;
        broadcastEvent("login_success", "player", "2");
        broadcastState();
        broadcastEvent("players_ready");
      }

    } else if (msgType == "PLAY_MATCH") {
      if (gameState == STATE_READY) {
        countdownStartTime = millis();
        gameState = STATE_COUNTDOWN;
        broadcastEvent("countdown");
        broadcastState();
      } else if (gameState == STATE_PAUSED) {
        gameState = STATE_PLAYING;
        matchStartTime += (millis() - gameOverStartTime); // adjust for pause
        broadcastEvent("match_resume");
        broadcastState();
      }

    } else if (msgType == "PAUSE_MATCH") {
      if (gameState == STATE_PLAYING || gameState == STATE_GOAL_SCORED) {
        gameOverStartTime = millis();
        gameState = STATE_PAUSED;
        broadcastEvent("match_pause");
        broadcastState();
      }

    } else if (msgType == "RESUME_MATCH") {
      if (gameState == STATE_PAUSED) {
        gameState = STATE_PLAYING;
        matchStartTime += (millis() - gameOverStartTime);
        broadcastEvent("match_resume");
        broadcastState();
      }

    } else if (msgType == "RESET_MATCH") {
      resetGame();

    } else if (msgType == "FOUL_PLAYER_1") {
      if (gameState == STATE_PLAYING || gameState == STATE_GOAL_SCORED) {
        player1.fouls++;
        broadcastEvent("foul", "player", "1");
        broadcastState();
      }

    } else if (msgType == "FOUL_PLAYER_2") {
      if (gameState == STATE_PLAYING || gameState == STATE_GOAL_SCORED) {
        player2.fouls++;
        broadcastEvent("foul", "player", "2");
        broadcastState();
      }

    } else if (msgType == "DOWNLOAD_RESULTS") {
      File file = LittleFS.open(FILENAME_CSV, FILE_READ);
      if (file) {
        String csvContent = file.readString();
        file.close();
        webSocket.sendTXT(num, csvContent);
        broadcastEvent("download_complete");
      } else {
        webSocket.sendTXT(num, "No CSV records found.");
      }
    }
  }
}

// --------------------------- GAME LOGIC FUNCTIONS ---------------------------
void resetGame() {
  gameState = STATE_IDLE;
  player1.loggedIn = false; player2.loggedIn = false;
  player1.goals = 0; player2.goals = 0;
  player1.fouls = 0; player2.fouls = 0;
  player1.name = ""; player2.name = "";
  winnerName = "";
  matchEnded = false;
  is_penalty_sudden_death = false;
  penalty_turn = 0; penalty_attempts_p1 = 0; penalty_attempts_p2 = 0;
  player1_penalty_goals = 0; player2_penalty_goals = 0;
  broadcastEvent("reset");
  broadcastState();
}

void handleGoalDetection() {
  static unsigned long lastGoalTime = 0;
  static bool sensorA_state = false;
  static bool sensorB_state = false;
  unsigned long now = millis();

  if (now - lastGoalTime < 1500) return; // Debounce

  bool a = !digitalRead(SENSOR_A_PIN);
  bool b = !digitalRead(SENSOR_B_PIN);

  if (a && !sensorA_state) {
    lastGoalTime = now;
    if (gameState == STATE_PLAYING) {
      player2.goals++;
      gameState = STATE_GOAL_SCORED;
      goalFlashStartTime = now;
      broadcastEvent("goal", "player", "2");
      broadcastState();
    } else if (gameState == STATE_PENALTY_SHOOTOUT) {
      if (penalty_turn == 1) {
        player2_penalty_goals++;
        penalty_attempts_p2++;
        penalty_turn = 0;
        penaltyTurnStartTime = now;
        broadcastEvent("penalty_scored", "player", "2");
        checkPenaltyEnd();
      }
    }
  }
  if (b && !sensorB_state) {
    lastGoalTime = now;
    if (gameState == STATE_PLAYING) {
      player1.goals++;
      gameState = STATE_GOAL_SCORED;
      goalFlashStartTime = now;
      broadcastEvent("goal", "player", "1");
      broadcastState();
    } else if (gameState == STATE_PENALTY_SHOOTOUT) {
      if (penalty_turn == 0) {
        player1_penalty_goals++;
        penalty_attempts_p1++;
        penalty_turn = 1;
        penaltyTurnStartTime = now;
        broadcastEvent("penalty_scored", "player", "1");
        checkPenaltyEnd();
      }
    }
  }
  sensorA_state = a;
  sensorB_state = b;
}

void checkPenaltyEnd() {
  if (is_penalty_sudden_death) {
    if (player1_penalty_goals != player2_penalty_goals) {
      endPenaltyShootout();
    }
  } else {
    if (penalty_attempts_p1 == 3 && penalty_attempts_p2 == 3) {
      if (player1_penalty_goals != player2_penalty_goals) {
        endPenaltyShootout();
      } else {
        is_penalty_sudden_death = true;
        penalty_turn = 0;
        penaltyTurnStartTime = millis();
        penalty_attempts_p1 = 0; penalty_attempts_p2 = 0;
        broadcastEvent("penalty_sudden_death");
        broadcastState();
      }
    }
  }
}

void endPenaltyShootout() {
  if (player1_penalty_goals > player2_penalty_goals) {
    winnerName = player1.name;
    broadcastEvent("winner", "winner", "1");
  } else if (player2_penalty_goals > player1_penalty_goals) {
    winnerName = player2.name;
    broadcastEvent("winner", "winner", "2");
  } else {
    winnerName = "DRAW";
    broadcastEvent("winner", "winner", "draw");
  }
  gameState = STATE_GAME_OVER;
  matchEnded = true;
  broadcastEvent("match_end");
  saveMatchResult();
  broadcastState();
}

void startPenaltyShootout() {
  gameState = STATE_PENALTY_SHOOTOUT;
  player1_penalty_goals = 0; player2_penalty_goals = 0;
  penalty_attempts_p1 = 0; penalty_attempts_p2 = 0;
  penalty_turn = 0;
  penaltyTurnStartTime = millis();
  is_penalty_sudden_death = false;
  broadcastEvent("penalty_start");
  broadcastState();
}

// --------------------------- SETUP & MAIN LOOP ---------------------------
void setup() {
  Serial.begin(115200);
  
  pinMode(SENSOR_A_PIN, INPUT);
  pinMode(SENSOR_B_PIN, INPUT);
  pinMode(LED_PIN, OUTPUT);

  if (!initLittleFS()) {
    Serial.println("LittleFS init failed!");
  }

  // SETTING UP THE ACCESS POINT
  WiFi.softAP("Crush'nDie", "12345678");
  Serial.print("AP IP address: ");
  Serial.println(WiFi.softAPIP());

  // --- WEBSERVER HANDLERS (ADAPTED TO ABEDILOOP PATTERN) ---
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
    request->send(LittleFS, "/index.html", "text/html");
  });
  
  server.serveStatic("/", LittleFS, "/");
  
  server.onNotFound([](AsyncWebServerRequest *request){
    request->send(LittleFS, "/index.html", "text/html");
  });
  // --- END WEB SERVER HANDLERS ---

  server.begin();

  webSocket.begin();
  webSocket.onEvent(handleWebSocketEvent);

  broadcastState();
}

void loop() {
  webSocket.loop();
  
  // AsyncWebServer does NOT require a `server.handleClient()` call in the loop. 
  // The line below can be safely removed. However, we must keep `webSocket.loop()`.

  unsigned long now = millis();

  // State Machine
  switch (gameState) {
    case STATE_COUNTDOWN:
      if (now - countdownStartTime >= 3000) {
        gameState = STATE_PLAYING;
        matchStartTime = now;
        matchEnded = false;
        player1.goals = 0; player2.goals = 0;
        player1.fouls = 0; player2.fouls = 0;
        winnerName = "";
        broadcastEvent("match_start");
        broadcastState();
      }
      break;

    case STATE_PLAYING:
      if (now - matchStartTime >= MATCH_DURATION_MS) {
        gameState = STATE_GAME_OVER;
        matchEnded = true;
        if (player1.goals > player2.goals) winnerName = player1.name;
        else if (player2.goals > player1.goals) winnerName = player2.name;
        else winnerName = "DRAW";
        gameOverStartTime = now;
        broadcastEvent("match_end");
        saveMatchResult();
        broadcastState();
      }
      handleGoalDetection();
      break;

    case STATE_GOAL_SCORED:
      if (now - goalFlashStartTime >= 1500) {
        gameState = STATE_PLAYING;
        broadcastState();
      }
      break;

    case STATE_PAUSED:
      break;

    case STATE_GAME_OVER:
      if (winnerName == "DRAW" && (now - gameOverStartTime >= 20000)) {
        startPenaltyShootout();
      }
      break;

    case STATE_PENALTY_SHOOTOUT:
      handleGoalDetection();
      if (now - penaltyTurnStartTime >= 10000) {
        penaltyTurnStartTime = now;
        if (!is_penalty_sudden_death) {
          penalty_turn = (penalty_turn == 0) ? 1 : 0;
        }
      }
      break;

    default: break;
  }

  // Periodic State Update (1 second)
  static unsigned long lastStateSend = 0;
  if (now - lastStateSend >= 1000) {
    lastStateSend = now;
    if (gameState == STATE_PLAYING || gameState == STATE_GOAL_SCORED || gameState == STATE_COUNTDOWN) {
      broadcastState();
    }
  }

  // Heartbeat LED
  static unsigned long lastLedToggle = 0;
  if (now - lastLedToggle >= 500) {
    lastLedToggle = now;
    digitalWrite(LED_PIN, !digitalRead(LED_PIN));
  }
}