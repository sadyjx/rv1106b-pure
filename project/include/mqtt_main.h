#ifndef __MQTT_MAIN_H_
#define __MQTT_MAIN_H_
#include"File_io.h"

#ifndef MQTT_PORT
#define MQTT_PORT 1883
#endif

enum mqtt_state
{
    MQTT_INIT_EN = 1,
    MQTT_CONNECTED_EN,
    MQTT_SUBSCRIB_EN,
    MQTT_PUBLISH_CYCLE_EN,
    MQTT_DISCONNECT,
    MQTT_ERROR    
};

//extern int udp_main();
extern int mqtt_init();
//extern int mqtt_main();
extern void on_disconnect(struct mosquitto *mosq, void *obj, int rc);
extern void on_message(struct mosquitto *mosq, void *obj, const struct mosquitto_message *message);
extern void on_connect(struct mosquitto *mosq, void *obj, int reason_code);
extern void on_subscribe(struct mosquitto *mosq, void *obj, int mid, int qos_count, const int *granted_qos);
extern int mqtt_publish_message_0100(struct mosquitto *mosq, DeviceInfo *dev_info_part);
#endif