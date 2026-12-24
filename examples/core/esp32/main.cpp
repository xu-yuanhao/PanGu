#include <Arduino.h>
extern "C" void probe(void);
extern "C" void send_line(const char *s) { Serial.println(s); }
extern "C" int receive_line(char *out, size_t cap, unsigned timeout) {
    unsigned start = millis();
    size_t n = 0;
    while (millis() - start < timeout) {
        int c = Serial.read();
        if (c < 0) { delay(1); continue; }
        if (c == '\r') continue;
        if (c == '\n') { out[n] = 0; return 1; }
        if (n + 1 >= cap) return 0;
        out[n++] = (char)c;
    }
    return 0;
}
static void task(void *) { probe(); vTaskDelete(nullptr); }
void setup() {
    Serial.begin(115200);
    if (xTaskCreate(task, "pangu", 24576, nullptr, 2, nullptr) != pdPASS)
        Serial.println("FAIL task");
}
void loop() { delay(1000); }
