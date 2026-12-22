/* Harness: DPS AMQP receive path. Real uamqp message objects, real transport callback. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

#include "azure_uamqp_c/amqpvalue.h"
#include "azure_c_shared_utility/gballoc.h"
#include "azure_c_shared_utility/platform.h"
#include "azure_c_shared_utility/xlogging.h"
#include "azure_c_shared_utility/crt_abstractions.h"
#include "azure_c_shared_utility/tlsio.h"
#include "azure_c_shared_utility/shared_util_options.h"
#include "azure_c_shared_utility/http_proxy_io.h"
#include "azure_c_shared_utility/urlencode.h"
#include "azure_c_shared_utility/strings.h"
#include "azure_c_shared_utility/azure_base64.h"
#include "azure_c_shared_utility/safe_math.h"
#include "azure_uamqp_c/message_sender.h"
#include "azure_uamqp_c/message_receiver.h"
#include "azure_uamqp_c/message.h"
#include "azure_uamqp_c/messaging.h"
#include "azure_uamqp_c/amqp_definitions.h"
#include "azure_uamqp_c/saslclientio.h"
#include "azure_uamqp_c/sasl_plain.h"
#include "azure_uamqp_c/amqp_definitions_application_properties.h"
#include "azure_prov_client/internal/prov_sasl_tpm.h"
#include "azure_prov_client/prov_client_const.h"
#include "azure_prov_client/internal/prov_transport_amqp_common.h"
#include "azure_prov_client/internal/prov_transport_private.h"

/* transport-layer stubs (not under test) */

#define messagesender_create(...) ((void*)1)
#define messagesender_open(...) (0)
#define messagesender_close(...) (0)
#define messagesender_destroy(...) ((void)0)
#define messagesender_set_trace(...) ((void)0)
#define messagesender_send_async(...) (0)
#define messagesender_dowork(...) ((void)0)
#define messagesender_set_max_message_size(...) (0)
#define messagereceiver_create(...) ((void*)1)
#define messagereceiver_open(...) (0)
#define messagereceiver_close(...) (0)
#define messagereceiver_destroy(...) ((void)0)
#define messagereceiver_set_trace(...) ((void)0)
#define messagereceiver_dowork(...) ((void)0)
#define messagereceiver_set_max_message_size(...) (0)
#define saslplain_get_interface() ((void*)1)
#define connection_dowork(...) ((void)0)
#define connection_create(...) ((void*)1)
#define connection_destroy(...) ((void)0)
#define connection_set_trace(...) ((void)0)
#define session_create(...) ((void*)1)
#define session_destroy(...) ((void)0)
#define session_begin(...) (0)
#define session_end(...) (0)
#define session_dowork(...) ((void)0)
#define session_set_incoming_window(...) (0)
#define session_set_outgoing_window(...) (0)
#define session_set_handle_max(...) (0)
#define link_create(...) ((void*)1)
#define link_destroy(...) ((void)0)
#define link_set_attach_properties(...) (0)
#define link_set_max_message_size(...) (0)
#define link_set_rcv_settle_mode(...) (0)
#define link_get_name(...) ("link")
#define message_sender_create(...) ((void*)1)
#define message_sender_destroy(...) ((void)0)
#define message_sender_set_trace(...) ((void)0)
#define message_sender_send_async(...) (0)
#define message_sender_dowork(...) ((void)0)
#define message_sender_set_max_message_size(...) (0)
#define message_receiver_create(...) ((void*)1)
#define message_receiver_destroy(...) ((void)0)
#define message_receiver_set_trace(...) ((void)0)
#define message_receiver_dowork(...) ((void)0)
#define message_receiver_set_max_message_size(...) (0)
#define xio_create(...) ((void*)1)
#define xio_destroy(...) ((void)0)
#define xio_open(...) (0)
#define xio_close(...) (0)
#define xio_send(...) (0)
#define xio_setoption(...) (0)
#define xio_dowork(...) ((void)0)
#define saslclientio_get_interface_description() ((void*)1)
#define saslmechanism_create(...) ((void*)1)
#define saslmechanism_destroy(...) ((void)0)
#define sasl_plain_get_interface() ((void*)1)
#define platform_get_default_tlsio() ((void*)1)
#define prov_sasltpm_get_interface() ((void*)1)
#define http_proxy_io_get_interface_description() ((void*)1)
#define wsio_get_interface_description() ((void*)1)

#include "prov_transport_amqp_common.c"


/* Minimal reply parser: the retry-after value is what this test observes, so the
   body only has to produce an ASSIGNING result and an operation id. */
static PROV_JSON_INFO* stub_process_json(const char* doc, void* ctx)
{
    (void)doc; (void)ctx;
    PROV_JSON_INFO* info = (PROV_JSON_INFO*)calloc(1, sizeof(PROV_JSON_INFO));
    if (info == NULL) return NULL;
    info->prov_status = PROV_DEVICE_TRANSPORT_STATUS_ASSIGNING;
    info->operation_id = (char*)malloc(3);
    if (info->operation_id != NULL) memcpy(info->operation_id, "op", 3);
    return info;
}

static uint32_t g_last_retry = 0;
static int g_status_calls = 0;

static void on_reg(PROV_DEVICE_TRANSPORT_RESULT r, BUFFER_HANDLE key, const char* hub, const char* dev, void* ctx)
{ (void)r; (void)key; (void)hub; (void)dev; (void)ctx; }

static void on_status(PROV_DEVICE_TRANSPORT_STATUS s, uint32_t ra, void* ctx)
{ (void)s; (void)ctx; g_status_calls++; g_last_retry = ra; }

static int deliver_with_int_retry(const char* json, int32_t retry_after, uint32_t* observed)
{
    PROV_TRANSPORT_AMQP_INFO info; memset(&info, 0, sizeof(info));
    info.amqp_state = AMQP_STATE_CONNECTED;
    info.transport_state = TRANSPORT_CLIENT_STATE_REG_SENT;
    info.json_parse_cb = stub_process_json;
    info.json_ctx = NULL;
    info.register_data_cb = on_reg;
    info.status_cb = on_status;
    info.connection = (void*)1;

    MESSAGE_HANDLE msg = message_create();
    if (msg == NULL) return -1;
    BINARY_DATA body; body.bytes = (unsigned char*)json; body.length = strlen(json);
    if (message_add_body_amqp_data(msg, body) != 0) { message_destroy(msg); return -1; }

    AMQP_VALUE map = amqpvalue_create_map();
    AMQP_VALUE k = amqpvalue_create_string("retry-after");
    AMQP_VALUE v = amqpvalue_create_int(retry_after);
    amqpvalue_set_map_value(map, k, v);
    amqpvalue_destroy(k); amqpvalue_destroy(v);
    AMQP_VALUE desc = amqpvalue_create_application_properties(map);
    message_set_application_properties(msg, desc);
    amqpvalue_destroy(desc); amqpvalue_destroy(map);

    g_last_retry = 0; g_status_calls = 0;
    (void)on_message_recv_callback(&info, msg);
    prov_transport_common_amqp_dowork((PROV_DEVICE_TRANSPORT_HANDLE)&info);
    message_destroy(msg);
    free(info.payload_data);
    free(info.operation_id);
    free(info.json_ctx);
    *observed = g_last_retry;
    return g_status_calls;
}

int main(void)
{
    const char* assigning = "{\"status\":\"assigning\",\"operationId\":\"op\"}";
    uint32_t got = 0;
    int failures = 0;

    struct { int32_t in; uint32_t want; } cases[] = {
        { -1,   PROV_GET_THROTTLE_TIME },
        { 3600, PROV_GET_THROTTLE_TIME },
        { 0,    PROV_GET_THROTTLE_TIME },
        { 5,    5 },
        { 300,  300 },
    };

    for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); i++)
    {
        int calls = deliver_with_int_retry(assigning, cases[i].in, &got);
        if (calls <= 0)
        {
            printf("FAIL retry-after(int)=%d: status callback not invoked\n", (int)cases[i].in);
            failures++;
        }
        else if (got != cases[i].want)
        {
            printf("FAIL retry-after(int)=%d: got %u, want %u\n", (int)cases[i].in, got, cases[i].want);
            failures++;
        }
        else
        {
            printf("PASS retry-after(int)=%d: %u\n", (int)cases[i].in, got);
        }
    }

    printf(failures ? "RESULT: %d failure(s)\n" : "RESULT: all %zu cases pass\n",
           failures ? failures : sizeof(cases)/sizeof(cases[0]));
    return failures ? 1 : 0;
}
