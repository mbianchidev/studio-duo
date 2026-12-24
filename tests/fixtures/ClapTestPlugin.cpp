#include <clap/clap.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <chrono>
#include <string>
#include <thread>

static std::string test_environment(const char* name)
{
#if defined(_WIN32)
    char* value = NULL;
    size_t size = 0;
    if (_dupenv_s(&value, &size, name) != 0)
    {
        fprintf(stderr, "Cannot read synthetic CLAP fixture configuration: %s\n", name);
        free(value);
        abort();
    }
    const std::string result = value != NULL ? value : "";
    free(value);
    return result;
#else
    const char* value = getenv(name);
    return value != NULL ? value : "";
#endif
}

typedef struct test_plugin {
    clap_plugin_t plugin;
    const clap_host_t* host;
    const clap_host_thread_check_t* thread_check;
    const clap_host_params_t* host_params;
    const clap_host_latency_t* host_latency;
    double parameters[302];
    uint32_t cookies[302];
    uint32_t thread_violations;
    uint32_t activation_count;
    uint32_t main_thread_callbacks;
    bool active;
    bool processing;
    bool requested_host_actions;
    bool requested_parameter_rescan;
    bool latency_change_requested;
    bool latency_change_reported;
    bool metadata_rescan_requested;
    uint32_t metadata_epoch;
    bool transport_diagnostics;
    bool render_diagnostics;
    bool hard_realtime;
    bool reject_offline_mode;
    bool reject_activation;
    clap_plugin_render_mode render_mode;
    uint32_t reset_count;
    bool multiple_audio_buses;
    uint32_t process_delay_milliseconds;
    uint32_t activation_delay_milliseconds;
} test_plugin_t;

static const char* features[] = {
    CLAP_PLUGIN_FEATURE_AUDIO_EFFECT,
    CLAP_PLUGIN_FEATURE_UTILITY,
    NULL
};

static const clap_plugin_descriptor_t descriptor = {
    .clap_version = CLAP_VERSION,
    .id = "dev.mbianchi.studioduo.test-gain",
    .name = "Studio Duo CLAP Test Gain",
    .vendor = "Studio Duo",
    .url = "https://github.com/synctune-music/studio-duo",
    .manual_url = "",
    .support_url = "",
    .version = "1.0.0",
    .description = "Deterministic CLAP host fixture",
    .features = features
};

static test_plugin_t* self(const clap_plugin_t* plugin)
{
    return (test_plugin_t*) plugin->plugin_data;
}

static void expect_main_thread(const clap_plugin_t* plugin)
{
    test_plugin_t* instance = self(plugin);
    if (instance->thread_check == NULL
        || !instance->thread_check->is_main_thread(instance->host))
        ++instance->thread_violations;
}

static void expect_audio_thread(const clap_plugin_t* plugin)
{
    test_plugin_t* instance = self(plugin);
    if (instance->thread_check == NULL
        || !instance->thread_check->is_audio_thread(instance->host))
        ++instance->thread_violations;
}

static bool plugin_init(const clap_plugin_t* plugin)
{
    expect_main_thread(plugin);
    return true;
}

static void plugin_destroy(const clap_plugin_t* plugin)
{
    expect_main_thread(plugin);
    free(self(plugin));
}

static bool plugin_activate(const clap_plugin_t* plugin,
                            double sample_rate,
                            uint32_t min_frames,
                            uint32_t max_frames)
{
    test_plugin_t* instance = self(plugin);
    expect_main_thread(plugin);
    instance->active = sample_rate > 0.0 && min_frames > 0 && max_frames >= min_frames
        && !instance->reject_activation;
    instance->reset_count = 0;
    ++instance->activation_count;
    if (instance->activation_count > 1 && instance->activation_delay_milliseconds > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(instance->activation_delay_milliseconds));
    if (test_environment("STUDIO_DUO_TEST_CLAP_ACTIVATION_VALUES") == "1")
        instance->parameters[0] = 0.75;
    return instance->active;
}

static void plugin_deactivate(const clap_plugin_t* plugin)
{
    expect_main_thread(plugin);
    self(plugin)->active = false;
}

static bool plugin_start_processing(const clap_plugin_t* plugin)
{
    expect_audio_thread(plugin);
    self(plugin)->processing = true;
    return true;
}

static void plugin_stop_processing(const clap_plugin_t* plugin)
{
    expect_audio_thread(plugin);
    self(plugin)->processing = false;
}

static void plugin_reset(const clap_plugin_t* plugin)
{
    expect_audio_thread(plugin);
    ++self(plugin)->reset_count;
}

static uint32_t input_event_count(const clap_input_events_t* events)
{
    return events != NULL ? events->size(events) : 0;
}

static clap_process_status plugin_process(const clap_plugin_t* plugin,
                                          const clap_process_t* process)
{
    test_plugin_t* instance = self(plugin);
    expect_audio_thread(plugin);
    if (instance->process_delay_milliseconds > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(instance->process_delay_milliseconds));
    if (!instance->requested_host_actions)
    {
        instance->requested_host_actions = true;
        instance->host->request_callback(instance->host);
        instance->host->request_process(instance->host);
        instance->host->request_restart(instance->host);
    }
    uint32_t event_index = 0;
    const uint32_t event_count = input_event_count(process->in_events);
    for (uint32_t frame = 0; frame < process->frames_count; ++frame)
    {
        while (event_index < event_count)
        {
            const clap_event_header_t* header =
                process->in_events->get(process->in_events, event_index);
            if (header == NULL || header->time > frame)
                break;
            if (header->space_id == CLAP_CORE_EVENT_SPACE_ID
                && header->type == CLAP_EVENT_PARAM_VALUE)
            {
                const clap_event_param_value_t* value =
                    (const clap_event_param_value_t*) header;
                if (value->param_id >= 1
                    && value->param_id <= 302
                    && value->cookie
                        != &instance->cookies[value->param_id - 1])
                    ++instance->thread_violations;
                if (value->param_id == 1)
                    instance->parameters[0] = value->value;
                else if (value->param_id >= 2
                         && (value->param_id <= 298
                             || value->param_id == 301
                             || value->param_id == 302))
                    instance->parameters[value->param_id - 1] =
                        value->value;
                if (value->param_id == 293
                    && value->value > 0.9
                    && !instance->latency_change_requested)
                {
                    instance->latency_change_requested = true;
                    instance->host->request_callback(
                        instance->host);
                }
                if (value->param_id == 292
                    && value->value > 0.9
                    && !instance->metadata_rescan_requested)
                {
                    instance->metadata_rescan_requested = true;
                    instance->host->request_callback(
                        instance->host);
                }
            }
            else if (header->space_id
                         == CLAP_CORE_EVENT_SPACE_ID
                     && header->type == CLAP_EVENT_MIDI
                     && header->size >= sizeof(clap_event_midi_t)
                     && process->out_events != NULL)
            {
                clap_event_midi_t output =
                    *(const clap_event_midi_t*) header;
                const uint8_t status = output.data[0] & 0xf0;
                if ((status == 0x80 || status == 0x90)
                    && output.data[1] < 127)
                    ++output.data[1];
                process->out_events->try_push(
                    process->out_events,
                    &output.header);
            }
            ++event_index;
        }

        for (uint32_t port = 0; port < process->audio_outputs_count; ++port)
        {
            clap_audio_buffer_t* output = &process->audio_outputs[port];
            for (uint32_t channel = 0; channel < output->channel_count; ++channel)
                output->data32[channel][frame] = 0.0f;
            const clap_audio_buffer_t* input =
                port < process->audio_inputs_count
                ? &process->audio_inputs[port]
                : NULL;
            for (uint32_t channel = 0; channel < output->channel_count; ++channel)
            {
                const float source =
                    input != NULL
                        && input->data32 != NULL
                        && channel < input->channel_count
                    ? input->data32[channel][frame]
                    : 0.0f;
                if (instance->render_diagnostics)
                    output->data32[channel][frame] = (instance->render_mode == CLAP_RENDER_OFFLINE ? 0.75f : 0.25f)
                        + (float) instance->reset_count / 1000.0f;
                else if (instance->transport_diagnostics)
                {
                    const clap_event_transport_t* clock = process->transport;
                    float value = -0.25f;
                    if (clock != NULL)
                    {
                        switch (frame % 8)
                        {
                            case 0: value = (float) (clock->tempo / 1000.0); break;
                            case 1: value = (float) clock->tsig_num / 64.0f; break;
                            case 2: value = (float) clock->tsig_denom / 64.0f; break;
                            case 3:
                                value = (float) (((clock->flags & CLAP_TRANSPORT_IS_PLAYING) != 0 ? 1 : 0)
                                    | ((clock->flags & CLAP_TRANSPORT_IS_RECORDING) != 0 ? 2 : 0)
                                    | ((clock->flags & CLAP_TRANSPORT_IS_LOOP_ACTIVE) != 0 ? 4 : 0)) / 7.0f;
                                break;
                            case 4: value = (float) ((double) clock->song_pos_beats / CLAP_BEATTIME_FACTOR / 1024.0); break;
                            case 5: value = (float) ((double) clock->song_pos_seconds / CLAP_SECTIME_FACTOR / 10.0); break;
                            case 6: value = (float) clock->bar_number / 1000.0f; break;
                            case 7: value = (float) ((double) clock->bar_start / CLAP_BEATTIME_FACTOR / 1024.0); break;
                        }
                    }
                    output->data32[channel][frame] = value;
                }
                else if (instance->multiple_audio_buses && port > 0)
                {
                    const auto* main = process->audio_inputs_count > 0 ? &process->audio_inputs[0] : NULL;
                    const auto source_channel = port == 2 && channel == 1 ? 1u : 0u;
                    const float main_source = main != NULL && main->data32 != NULL && source_channel < main->channel_count
                        ? main->data32[source_channel][frame] : 0.0f;
                    output->data32[channel][frame] = main_source * (port == 1 ? 0.25f : channel == 0 ? 0.75f : 0.125f);
                }
                else
                    output->data32[channel][frame] += source * (float) instance->parameters[0];
            }
        }
    }
    return CLAP_PROCESS_CONTINUE;
}

static uint32_t audio_ports_count(const clap_plugin_t* plugin, bool is_input)
{
    expect_main_thread(plugin);
    return self(plugin)->multiple_audio_buses ? is_input ? 2u : 3u : 1u;
}

static bool audio_ports_get(const clap_plugin_t* plugin,
                            uint32_t index,
                            bool is_input,
                            clap_audio_port_info_t* info)
{
    expect_main_thread(plugin);
    if (index >= audio_ports_count(plugin, is_input) || info == NULL)
        return false;
    memset(info, 0, sizeof(*info));
    info->id = (is_input ? 10 : 20) + index;
    snprintf(info->name, sizeof(info->name), "%s", is_input ? index == 0 ? "Input" : "Sidechain"
        : index == 0 ? "Output" : index == 1 ? "Mono auxiliary" : "Stereo auxiliary");
    info->flags = index == 0 ? CLAP_AUDIO_PORT_IS_MAIN : 0;
    info->channel_count = is_input || index == 2 ? 2u : 1u;
    info->port_type = info->channel_count == 2 ? CLAP_PORT_STEREO : CLAP_PORT_MONO;
    info->in_place_pair = CLAP_INVALID_ID;
    return true;
}

static uint32_t params_count(const clap_plugin_t* plugin)
{
    expect_main_thread(plugin);
    return 300;
}

static clap_id parameter_id_for_index(
    const clap_plugin_t* plugin,
    uint32_t index)
{
    if (self(plugin)->metadata_epoch == 0)
        return index + 1;
    if (index < 249)
        return index + 1;
    if (self(plugin)->metadata_epoch == 1)
    {
        if (index < 299)
            return index + 2;
        return 301;
    }
    if (index < 299)
        return index + 3;
    return 302;
}

static bool params_get_info(const clap_plugin_t* plugin,
                            uint32_t index,
                            clap_param_info_t* info)
{
    expect_main_thread(plugin);
    if (index >= params_count(plugin) || info == NULL)
        return false;
    memset(info, 0, sizeof(*info));
    const clap_id parameter_id =
        parameter_id_for_index(plugin, index);
    info->id = parameter_id;
    info->flags = parameter_id == 299
            || parameter_id == 300
        ? CLAP_PARAM_IS_READONLY
        : CLAP_PARAM_IS_AUTOMATABLE;
    if (parameter_id == 298)
        info->flags |= CLAP_PARAM_REQUIRES_PROCESS;
    if (parameter_id == 1)
        snprintf(
            info->name,
            sizeof(info->name),
            "%s",
            self(plugin)->metadata_epoch > 0
                ? "Gain rescanned"
                : "Gain");
    else if (parameter_id == 299)
        snprintf(info->name, sizeof(info->name), "Main thread callbacks");
    else if (parameter_id == 300)
        snprintf(info->name, sizeof(info->name), "Thread violations");
    else if (parameter_id == 301)
        snprintf(info->name, sizeof(info->name), "Added parameter");
    else if (parameter_id == 302)
        snprintf(
            info->name,
            sizeof(info->name),
            "Second added parameter");
    else
        snprintf(info->name, sizeof(info->name), "Parameter %u", parameter_id);
    info->min_value = parameter_id == 2 ? -24.0 : 0.0;
    info->max_value = parameter_id == 2
        ? 24.0
        : parameter_id == 299 || parameter_id == 300
        ? 1000.0
        : 1.0;
    info->default_value = parameter_id == 2
        ? 0.0
        : parameter_id == 299 || parameter_id == 300
        ? 0.0
        : 0.5;
    info->cookie =
        &self(plugin)->cookies[parameter_id - 1];
    return true;
}

static bool params_get_value(const clap_plugin_t* plugin,
                             clap_id param_id,
                             double* value)
{
    expect_main_thread(plugin);
    if (param_id < 1 || param_id > 302
        || (self(plugin)->metadata_epoch > 0
            && param_id == 250)
        || (self(plugin)->metadata_epoch > 1
            && param_id == 251)
        || value == NULL)
        return false;
    if (param_id == 299)
        *value = self(plugin)->main_thread_callbacks;
    else if (param_id == 300)
        *value = self(plugin)->thread_violations;
    else if (param_id <= 298)
        *value = self(plugin)->parameters[param_id - 1];
    else
        *value = self(plugin)->parameters[param_id - 1];
    return true;
}

static bool params_value_to_text(const clap_plugin_t* plugin,
                                 clap_id param_id,
                                 double value,
                                 char* text,
                                 uint32_t capacity)
{
    expect_main_thread(plugin);
    if (param_id < 1 || param_id > 302
        || (self(plugin)->metadata_epoch > 0
            && param_id == 250)
        || (self(plugin)->metadata_epoch > 1
            && param_id == 251)
        || text == NULL || capacity == 0)
        return false;
    snprintf(text, capacity, "%.3f", value);
    return true;
}

static bool params_text_to_value(const clap_plugin_t* plugin,
                                 clap_id param_id,
                                 const char* text,
                                 double* value)
{
    expect_main_thread(plugin);
    if (param_id < 1 || param_id > 298
        || text == NULL || value == NULL)
        return false;
    *value = strtod(text, NULL);
    return true;
}

static void params_flush(const clap_plugin_t* plugin,
                         const clap_input_events_t* input,
                         const clap_output_events_t* output)
{
    (void) output;
    if (self(plugin)->active)
        expect_audio_thread(plugin);
    else
        expect_main_thread(plugin);
    const uint32_t count = input_event_count(input);
    for (uint32_t index = 0; index < count; ++index)
    {
        const clap_event_header_t* header = input->get(input, index);
        if (header != NULL
            && header->space_id == CLAP_CORE_EVENT_SPACE_ID
            && header->type == CLAP_EVENT_PARAM_VALUE)
        {
            const clap_event_param_value_t* value =
                (const clap_event_param_value_t*) header;
            if (value->param_id >= 1
                && value->param_id <= 301
                && value->cookie
                    != &self(plugin)->cookies[value->param_id - 1])
                ++self(plugin)->thread_violations;
            if (value->param_id == 298)
                ++self(plugin)->thread_violations;
            if (value->param_id >= 1 && value->param_id <= 298)
                self(plugin)->parameters[value->param_id - 1] =
                    value->value;
        }
    }
}

static int64_t state_write(const clap_ostream_t* stream,
                           const void* data,
                           uint64_t size)
{
    return stream->write(stream, data, size);
}

static int64_t state_read(const clap_istream_t* stream,
                          void* data,
                          uint64_t size)
{
    return stream->read(stream, data, size);
}

enum {
    state_magic = 0x53445453,
    state_version = 1,
    legacy_parameter_count = 301,
    current_parameter_count = 302
};

typedef struct test_state_header {
    uint32_t magic;
    uint32_t version;
    uint32_t parameter_count;
} test_state_header_t;

static bool state_save(const clap_plugin_t* plugin,
                       const clap_ostream_t* stream)
{
    expect_main_thread(plugin);
    if (self(plugin)->parameters[295] > 0.9)
        return false;
    const test_state_header_t header = {
        .magic = state_magic,
        .version = state_version,
        .parameter_count = current_parameter_count
    };
    if (state_write(stream, &header, sizeof(header))
        != (int64_t) sizeof(header))
        return false;
    const uint64_t parameter_bytes =
        self(plugin)->parameters[296] > 0.9
        ? sizeof(self(plugin)->parameters) / 2
        : sizeof(self(plugin)->parameters);
    return state_write(
               stream,
               self(plugin)->parameters,
               parameter_bytes)
        == (int64_t) parameter_bytes;
}

static bool state_load(const clap_plugin_t* plugin,
                       const clap_istream_t* stream)
{
    expect_main_thread(plugin);
    test_state_header_t header;
    if (state_read(stream, &header, sizeof(header))
        != (int64_t) sizeof(header))
        return false;
    double parameters[current_parameter_count] = { 0 };
    uint32_t parameter_count = 0;
    if (header.magic == state_magic)
    {
        if (header.version != state_version
            || header.parameter_count != current_parameter_count
            || state_read(
                   stream,
                   parameters,
                   sizeof(parameters))
                != (int64_t) sizeof(parameters))
            return false;
        parameter_count = current_parameter_count;
    }
    else
    {
        memcpy(parameters, &header, sizeof(header));
        const uint64_t remaining =
            sizeof(double) * legacy_parameter_count
            - sizeof(header);
        if (state_read(
                stream,
                ((uint8_t*) parameters) + sizeof(header),
                remaining)
            != (int64_t) remaining)
            return false;
        parameter_count = legacy_parameter_count;
    }
    if (parameters[294] > 0.9)
    {
        self(plugin)->parameters[0] = 0.125;
        return false;
    }
    memcpy(
        self(plugin)->parameters,
        parameters,
        sizeof(double) * parameter_count);
    return true;
}

static uint32_t latency_get(const clap_plugin_t* plugin)
{
    expect_main_thread(plugin);
    if (self(plugin)->latency_change_reported)
        return 64;
    return self(plugin)->activation_count > 1 ? 32 : 0;
}

static uint32_t tail_get(const clap_plugin_t* plugin)
{
    expect_main_thread(plugin);
    return 0;
}

static const clap_plugin_audio_ports_t audio_ports = {
    .count = audio_ports_count,
    .get = audio_ports_get
};

static uint32_t note_ports_count(
    const clap_plugin_t* plugin,
    bool is_input)
{
    expect_main_thread(plugin);
    (void) is_input;
    return 1;
}

static bool note_ports_get(
    const clap_plugin_t* plugin,
    uint32_t index,
    bool is_input,
    clap_note_port_info_t* info)
{
    expect_main_thread(plugin);
    if (index != 0 || info == NULL)
        return false;
    memset(info, 0, sizeof(*info));
    info->id = is_input ? 30 : 40;
    info->supported_dialects = CLAP_NOTE_DIALECT_MIDI;
    info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI;
    snprintf(
        info->name,
        sizeof(info->name),
        "%s",
        is_input ? "MIDI Input" : "MIDI Output");
    return true;
}

static const clap_plugin_note_ports_t note_ports = {
    .count = note_ports_count,
    .get = note_ports_get
};

static const clap_plugin_params_t params = {
    .count = params_count,
    .get_info = params_get_info,
    .get_value = params_get_value,
    .value_to_text = params_value_to_text,
    .text_to_value = params_text_to_value,
    .flush = params_flush
};

static const clap_plugin_state_t state = {
    .save = state_save,
    .load = state_load
};

static const clap_plugin_latency_t latency = {
    .get = latency_get
};

static const clap_plugin_tail_t tail = {
    .get = tail_get
};

static bool render_requires_realtime(const clap_plugin_t* plugin)
{
    expect_main_thread(plugin);
    return self(plugin)->hard_realtime;
}

static bool render_set(const clap_plugin_t* plugin, clap_plugin_render_mode mode)
{
    expect_main_thread(plugin);
    test_plugin_t* instance = self(plugin);
    if (instance->active || (mode != CLAP_RENDER_REALTIME && mode != CLAP_RENDER_OFFLINE)
        || (mode == CLAP_RENDER_OFFLINE && instance->reject_offline_mode))
        return false;
    instance->render_mode = mode;
    return true;
}

static const clap_plugin_render_t rendering = {
    .has_hard_realtime_requirement = render_requires_realtime,
    .set = render_set
};

static const void* plugin_get_extension(const clap_plugin_t* plugin,
                                        const char* id)
{
    (void) plugin;
    if (strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0)
        return &audio_ports;
    if (strcmp(id, CLAP_EXT_NOTE_PORTS) == 0)
        return &note_ports;
    if (strcmp(id, CLAP_EXT_PARAMS) == 0)
        return &params;
    if (strcmp(id, CLAP_EXT_STATE) == 0)
        return &state;
    if (strcmp(id, CLAP_EXT_LATENCY) == 0)
        return &latency;
    if (strcmp(id, CLAP_EXT_TAIL) == 0)
        return &tail;
    if (strcmp(id, CLAP_EXT_RENDER) == 0)
        return &rendering;
    return NULL;
}

static void plugin_on_main_thread(const clap_plugin_t* plugin)
{
    expect_main_thread(plugin);
    ++self(plugin)->main_thread_callbacks;
    if (!self(plugin)->requested_parameter_rescan
        && self(plugin)->host_params != NULL)
    {
        self(plugin)->requested_parameter_rescan = true;
        self(plugin)->metadata_epoch = 1;
        self(plugin)->host_params->rescan(
            self(plugin)->host,
            CLAP_PARAM_RESCAN_INFO | CLAP_PARAM_RESCAN_ALL);
    }
    if (self(plugin)->latency_change_requested
        && !self(plugin)->latency_change_reported
        && self(plugin)->host_latency != NULL)
    {
        self(plugin)->latency_change_reported = true;
        self(plugin)->host_latency->changed(
            self(plugin)->host);
    }
    if (self(plugin)->metadata_rescan_requested
        && self(plugin)->metadata_epoch < 2
        && self(plugin)->host_params != NULL)
    {
        self(plugin)->metadata_epoch = 2;
        self(plugin)->host_params->rescan(
            self(plugin)->host,
            CLAP_PARAM_RESCAN_INFO | CLAP_PARAM_RESCAN_ALL);
    }
}

static const clap_plugin_t* create_plugin(const clap_plugin_factory_t* factory,
                                          const clap_host_t* host,
                                          const char* plugin_id)
{
    (void) factory;
    (void) host;
    if (strcmp(plugin_id, descriptor.id) != 0)
        return NULL;
    test_plugin_t* instance = (test_plugin_t*) calloc(1, sizeof(*instance));
    if (instance == NULL)
        return NULL;
    instance->host = host;
    instance->transport_diagnostics = test_environment("STUDIO_DUO_TEST_CLAP_TRANSPORT") == "1";
    instance->render_diagnostics = test_environment("STUDIO_DUO_TEST_CLAP_RENDER_DIAGNOSTICS") == "1";
    instance->multiple_audio_buses = test_environment("STUDIO_DUO_TEST_CLAP_MULTIBUS") == "1";
    const auto render_policy = test_environment("STUDIO_DUO_TEST_CLAP_RENDER_POLICY");
    instance->hard_realtime = render_policy == "hard-realtime";
    instance->reject_offline_mode = render_policy == "reject-offline";
    instance->reject_activation = render_policy == "reject-activation";
    const auto process_delay = test_environment("STUDIO_DUO_TEST_CLAP_PROCESS_DELAY_MS");
    if (!process_delay.empty())
    {
        const int milliseconds = atoi(process_delay.c_str());
        if (milliseconds > 0 && milliseconds <= 1000)
            instance->process_delay_milliseconds = (uint32_t) milliseconds;
    }
    const auto activation_delay = test_environment("STUDIO_DUO_TEST_CLAP_ACTIVATE_DELAY_MS");
    if (!activation_delay.empty())
    {
        const int milliseconds = atoi(activation_delay.c_str());
        if (milliseconds > 0 && milliseconds <= 1000)
            instance->activation_delay_milliseconds = (uint32_t) milliseconds;
    }
    instance->thread_check =
        (const clap_host_thread_check_t*) host->get_extension(
            host,
            CLAP_EXT_THREAD_CHECK);
    instance->host_params =
        (const clap_host_params_t*) host->get_extension(
            host,
            CLAP_EXT_PARAMS);
    instance->host_latency =
        (const clap_host_latency_t*) host->get_extension(
            host,
            CLAP_EXT_LATENCY);
    for (uint32_t index = 0; index < 302; ++index)
    {
        instance->cookies[index] = index + 1;
    }
    for (uint32_t index = 0; index < 298; ++index)
        instance->parameters[index] = 0.5;
    instance->parameters[1] = 0.0;
    if (instance->thread_check == NULL
        || !instance->thread_check->is_main_thread(host))
        ++instance->thread_violations;
    instance->plugin.desc = &descriptor;
    instance->plugin.plugin_data = instance;
    instance->plugin.init = plugin_init;
    instance->plugin.destroy = plugin_destroy;
    instance->plugin.activate = plugin_activate;
    instance->plugin.deactivate = plugin_deactivate;
    instance->plugin.start_processing = plugin_start_processing;
    instance->plugin.stop_processing = plugin_stop_processing;
    instance->plugin.reset = plugin_reset;
    instance->plugin.process = plugin_process;
    instance->plugin.get_extension = plugin_get_extension;
    instance->plugin.on_main_thread = plugin_on_main_thread;
    return &instance->plugin;
}

static uint32_t factory_count(const clap_plugin_factory_t* factory)
{
    (void) factory;
    return 1;
}

static const clap_plugin_descriptor_t* factory_descriptor(
    const clap_plugin_factory_t* factory,
    uint32_t index)
{
    (void) factory;
    return index == 0 ? &descriptor : NULL;
}

static const clap_plugin_factory_t factory = {
    .get_plugin_count = factory_count,
    .get_plugin_descriptor = factory_descriptor,
    .create_plugin = create_plugin
};

static bool entry_init(const char* plugin_path)
{
    return plugin_path != NULL;
}

static void entry_deinit(void)
{
}

static const void* entry_get_factory(const char* factory_id)
{
    return strcmp(factory_id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &factory : NULL;
}

CLAP_EXPORT const clap_plugin_entry_t clap_entry = {
    .clap_version = CLAP_VERSION,
    .init = entry_init,
    .deinit = entry_deinit,
    .get_factory = entry_get_factory
};
