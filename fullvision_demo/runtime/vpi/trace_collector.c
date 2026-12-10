/**
 * VPI Trace Collector - iverilog VPI插件
 *
 * 功能：在每个时钟上升沿采集所有寄存器和top输入的值
 *
 * 使用方法：
 * 1. 编译: iverilog-vpi trace_collector.c
 * 2. 仿真: vvp -M. -mtrace_collector sim.vvp
 *
 * 在testbench中调用:
 *   initial begin
 *     $trace_init("signal_list.txt", "dut.clk", "trace.txt");
 *   end
 *
 *   // 仿真结束时
 *   initial begin
 *     #1000;
 *     $trace_finish;
 *     $finish;
 *   end
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vpi_user.h>

/* 配置 */
#define MAX_SIGNALS 32768
#define MAX_NAME_LEN 512
#define MAX_CLOCKS 64

/* 全局状态 */
static vpiHandle signal_handles[MAX_SIGNALS];
static char signal_names[MAX_SIGNALS][MAX_NAME_LEN];
static int signal_widths[MAX_SIGNALS];
static int signal_is_latch[MAX_SIGNALS];
static int num_signals = 0;

static FILE* trace_file = NULL;
static PLI_INT64 current_time = 0;
static int last_clk_values[MAX_CLOCKS];
static int num_clocks = 0;
static int sample_both_edges = 0;
static int initialized = 0;
static int pending_ro_sample = 0;
static PLI_INT64 tick_period = 0;
static int checkpoint_interval = 1;
static PLI_INT64 sample_index = 0;

static void schedule_readonly_sample(void);
static void schedule_next_tick(void);

/**
 * 解析 VPI 信号句柄，兼容 Yosys flatten 后带点/方括号的转义标识符（如 testbench.dut.\u_core0.pc）
 */
static vpiHandle resolve_vpi_handle(const char* probe_name) {
    vpiHandle handle = vpi_handle_by_name((char*)probe_name, NULL);
    if (handle != NULL) {
        return handle;
    }

    /* 尝试在每个 '.' 位置把剩余后缀作为 Verilog 转义标识符 \<rest> 查找 */
    const char* p = strchr(probe_name, '.');
    while (p != NULL) {
        size_t prefix_len = (size_t)(p - probe_name + 1);
        const char* rest = p + 1;
        if (rest[0] != '\0' && rest[0] != '\\' && prefix_len + strlen(rest) + 2 < MAX_NAME_LEN) {
            char escaped[MAX_NAME_LEN];
            memcpy(escaped, probe_name, prefix_len);
            escaped[prefix_len] = '\\';
            strcpy(escaped + prefix_len + 1, rest);
            handle = vpi_handle_by_name(escaped, NULL);
            if (handle != NULL) {
                return handle;
            }
        }
        p = strchr(p + 1, '.');
    }

    /* 兜底：子模块内黑盒实例经 flatten 后实例名含点（如 testbench.dut.\u_exec.u_dsp 的端口 y） */
    const char* last_dot = strrchr(probe_name, '.');
    if (last_dot != NULL && last_dot > probe_name) {
        size_t parent_len = (size_t)(last_dot - probe_name);
        const char* leaf = last_dot + 1;
        if (parent_len < MAX_NAME_LEN && leaf[0] != '\0') {
            char parent_path[MAX_NAME_LEN];
            memcpy(parent_path, probe_name, parent_len);
            parent_path[parent_len] = '\0';
            vpiHandle parent_h = resolve_vpi_handle(parent_path);
            if (parent_h != NULL) {
                handle = vpi_handle_by_name((char*)leaf, parent_h);
                if (handle != NULL) {
                    return handle;
                }
            }
        }
    }

    return NULL;
}

/**
 * 从配置文件加载需要采集的信号列表
 * 文件格式：每行一个信号，格式为 <vpi_probe_name> <width> [input|latch] [trace_alias]
 * - 当指定 trace_alias 时，VPI 从 vpi_probe_name 采样（如黑盒读口 testbench.dut.u_dmem.rdata），
 *   写入 trace 文件时使用 trace_alias（如离线伪主输入 testbench.dut.__fv_bb_u_dmem_rdata）
 */
static int load_signal_list(const char* config_file) {
    FILE* f = fopen(config_file, "r");
    if (!f) {
        vpi_printf("ERROR: Cannot open signal config file: %s\n", config_file);
        return 0;
    }

    num_signals = 0;
    char line[MAX_NAME_LEN * 2];
    while (fgets(line, sizeof(line), f) && num_signals < MAX_SIGNALS) {
        /* 去除换行符 */
        line[strcspn(line, "\n\r")] = 0;
        if (strlen(line) == 0) continue;

        /* 解析探针名、位宽、可选类型 (input/latch) 与可选 trace 别名 */
        char probe_name[MAX_NAME_LEN];
        char kind[64] = "input";
        char alias_name[MAX_NAME_LEN];
        int width = 1;
        int parsed = sscanf(line, "%511s %d %63s %511s", probe_name, &width, kind, alias_name);
        if (parsed < 1) {
            continue;
        }

        /* 获取信号句柄 */
        vpiHandle handle = resolve_vpi_handle(probe_name);
        if (handle == NULL) {
            vpi_printf("WARNING: Signal not found: %s\n", probe_name);
            continue;
        }

        const char* out_name = (parsed >= 4) ? alias_name : probe_name;
        signal_handles[num_signals] = handle;
        strncpy(signal_names[num_signals], out_name, MAX_NAME_LEN - 1);
        signal_names[num_signals][MAX_NAME_LEN - 1] = '\0';
        signal_widths[num_signals] = vpi_get(vpiSize, handle);
        signal_is_latch[num_signals] = (parsed >= 3 && strcmp(kind, "latch") == 0) ? 1 : 0;

        if (parsed >= 4) {
            vpi_printf("Registered signal: %s -> %s (width=%d, type=%s)\n",
                       probe_name, signal_names[num_signals], signal_widths[num_signals],
                       signal_is_latch[num_signals] ? "latch" : "input");
        } else {
            vpi_printf("Registered signal: %s (width=%d, type=%s)\n",
                       signal_names[num_signals], signal_widths[num_signals],
                       signal_is_latch[num_signals] ? "latch" : "input");
        }
        num_signals++;
    }

    fclose(f);
    vpi_printf("Total signals to trace: %d\n", num_signals);
    return 1;
}

/**
 * 采集一次信号值
 * checkpoint模式：采集全部信号 (PI + Latch)
 * 非checkpoint模式：只采集 PI (signal_is_latch == 0)
 */
static void sample_signals(void) {
    if (!trace_file) return;

    int is_checkpoint = (checkpoint_interval <= 1) || ((sample_index % checkpoint_interval) == 0);

    s_vpi_value value;
    value.format = vpiBinStrVal;

    /* 写入时间戳与帧类型 */
    if (checkpoint_interval > 1) {
        fprintf(trace_file, "#%lld %s\n", (long long)current_time,
                is_checkpoint ? "@checkpoint" : "@pi");
    } else {
        fprintf(trace_file, "#%lld\n", (long long)current_time);
    }

    /* 采集信号 */
    for (int i = 0; i < num_signals; i++) {
        if (!is_checkpoint && signal_is_latch[i]) {
            continue;
        }
        vpi_get_value(signal_handles[i], &value);
        fprintf(trace_file, "%s %s\n", signal_names[i], value.value.str);
    }

    sample_index++;
    fflush(trace_file);
}

/**
 * 独立 tick 定时器回调：在每个 tick 时刻预约 ReadOnlySynch 采样
 */
static PLI_INT32 tick_delay_callback(p_cb_data cb_data) {
    (void)cb_data;
    if (!initialized || !trace_file) return 0;

    schedule_readonly_sample();
    return 0;
}

/**
 * 预约下一个独立 tick (延迟 tick_period)
 */
static void schedule_next_tick(void) {
    if (!initialized || !trace_file || tick_period <= 0) return;

    s_cb_data cb_data;
    s_vpi_time time_s;

    time_s.type = vpiSimTime;
    time_s.high = (PLI_UINT32)((PLI_UINT64)tick_period >> 32);
    time_s.low = (PLI_UINT32)((PLI_UINT64)tick_period & 0xFFFFFFFFULL);

    cb_data.reason = cbAfterDelay;
    cb_data.cb_rtn = tick_delay_callback;
    cb_data.obj = NULL;
    cb_data.time = &time_s;
    cb_data.value = NULL;
    cb_data.user_data = NULL;

    vpi_register_cb(&cb_data);
}

/**
 * 在当前时间步的 ReadOnlySynch 阶段采样（NBA 和组合逻辑传播均已稳定，与 VCD 对齐）
 */
static PLI_INT32 readonly_synch_callback(p_cb_data cb_data) {
    (void)cb_data;
    pending_ro_sample = 0;

    if (!initialized || !trace_file) return 0;

    s_vpi_time time_s;
    time_s.type = vpiSimTime;
    vpi_get_time(NULL, &time_s);
    current_time = ((PLI_INT64)time_s.high << 32) | time_s.low;

    sample_signals();

    if (tick_period > 0) {
        schedule_next_tick();
    }
    return 0;
}

/**
 * 预约在当前时间步末尾 (cbReadOnlySynch) 采样一次
 */
static void schedule_readonly_sample(void) {
    if (pending_ro_sample || !trace_file) return;

    s_cb_data cb_data;
    s_vpi_time time_s;

    time_s.type = vpiSimTime;
    time_s.high = 0;
    time_s.low = 0;

    cb_data.reason = cbReadOnlySynch;
    cb_data.cb_rtn = readonly_synch_callback;
    cb_data.obj = NULL;
    cb_data.time = &time_s;
    cb_data.value = NULL;
    cb_data.user_data = NULL;

    if (vpi_register_cb(&cb_data) != NULL) {
        pending_ro_sample = 1;
    } else {
        vpi_printf("WARNING: Failed to register cbReadOnlySynch, sampling immediately\n");
        sample_signals();
    }
}

/**
 * 时钟变化回调（支持单时钟上升沿模式与多时钟/双边沿事件驱动模式）
 */
static PLI_INT32 clock_callback(p_cb_data cb_data) {
    int clk_idx = (int)(intptr_t)cb_data->user_data;
    if (clk_idx < 0 || clk_idx >= num_clocks) return 0;

    /* 获取当前仿真时间 */
    s_vpi_time time_s;
    time_s.type = vpiSimTime;
    vpi_get_time(NULL, &time_s);
    current_time = ((PLI_INT64)time_s.high << 32) | time_s.low;

    /* 获取时钟当前值 */
    s_vpi_value clk_value;
    clk_value.format = vpiIntVal;
    vpi_get_value(cb_data->obj, &clk_value);

    int cur_val = clk_value.value.integer;
    int prev_val = last_clk_values[clk_idx];

    if (sample_both_edges) {
        if (cur_val != prev_val) {
            schedule_readonly_sample();
        }
    } else {
        /* 传统单时钟上升沿模式 */
        if (cur_val == 1 && prev_val == 0) {
            schedule_readonly_sample();
        }
    }

    last_clk_values[clk_idx] = cur_val;

    return 0;
}

/**
 * 注册时钟边沿监听（支持逗号分隔的多时钟列表，如 "testbench.clk_fast,testbench.clk_slow"）
 */
static int register_clock_callbacks(const char* clk_list) {
    char buf[MAX_NAME_LEN];
    strncpy(buf, clk_list, MAX_NAME_LEN - 1);
    buf[MAX_NAME_LEN - 1] = '\0';

    num_clocks = 0;
    char* token = strtok(buf, ",");
    while (token != NULL && num_clocks < MAX_CLOCKS) {
        while (*token == ' ' || *token == '\t') token++;
        char* end = token + strlen(token);
        while (end > token && (end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
        if (*token == '\0') {
            token = strtok(NULL, ",");
            continue;
        }

        vpiHandle clk_handle = vpi_handle_by_name((PLI_BYTE8*)token, NULL);
        if (clk_handle == NULL) {
            vpi_printf("ERROR: Clock signal not found: %s\n", token);
            return 0;
        }

        s_vpi_value init_val;
        init_val.format = vpiIntVal;
        vpi_get_value(clk_handle, &init_val);
        last_clk_values[num_clocks] = init_val.value.integer;

        s_cb_data cb_data;
        s_vpi_time time_s;
        s_vpi_value value_s;

        time_s.type = vpiSuppressTime;
        value_s.format = vpiSuppressVal;

        cb_data.reason = cbValueChange;
        cb_data.cb_rtn = clock_callback;
        cb_data.obj = clk_handle;
        cb_data.time = &time_s;
        cb_data.value = &value_s;
        cb_data.user_data = (PLI_BYTE8*)(intptr_t)num_clocks;

        vpiHandle cb_handle = vpi_register_cb(&cb_data);
        if (cb_handle == NULL) {
            vpi_printf("ERROR: Failed to register clock callback on: %s\n", token);
            return 0;
        }

        vpi_printf("Registered clock callback on: %s\n", token);
        num_clocks++;
        token = strtok(NULL, ",");
    }

    if (num_clocks == 0) {
        vpi_printf("ERROR: No valid clock signal specified\n");
        return 0;
    }

    /* 多时钟或两阶段事件驱动模式监听双边沿，保证 posedge/negedge 与多时钟交错精确采样 */
    sample_both_edges = (num_clocks > 1 || checkpoint_interval > 1) ? 1 : 0;
    if (sample_both_edges) {
        vpi_printf("Event-driven multi/dual-edge clock sampling enabled (%d clock(s), checkpoint_interval=%d)\n",
                   num_clocks, checkpoint_interval);
    }
    return 1;
}

/**
 * $trace_init 系统任务
 * 参数: config_file, clock_signal, output_file
 */
static PLI_INT32 trace_init_calltf(PLI_BYTE8* user_data) {
    (void)user_data;

    if (initialized) {
        vpi_printf("WARNING: trace_init already called\n");
        return 0;
    }

    vpiHandle systf_handle = vpi_handle(vpiSysTfCall, NULL);
    vpiHandle args_iter = vpi_iterate(vpiArgument, systf_handle);
    if (args_iter == NULL) {
        vpi_printf("ERROR: $trace_init requires 3 arguments\n");
        return 0;
    }

    s_vpi_value val;
    val.format = vpiStringVal;

    /* 参数1: 配置文件路径 */
    vpiHandle arg = vpi_scan(args_iter);
    if (arg == NULL) {
        vpi_printf("ERROR: Missing config file argument\n");
        return 0;
    }
    vpi_get_value(arg, &val);
    char config_file[MAX_NAME_LEN];
    strncpy(config_file, val.value.str, MAX_NAME_LEN - 1);

    /* 参数2: 时钟信号名 */
    arg = vpi_scan(args_iter);
    if (arg == NULL) {
        vpi_printf("ERROR: Missing clock signal argument\n");
        return 0;
    }
    vpi_get_value(arg, &val);
    char clk_name[MAX_NAME_LEN];
    strncpy(clk_name, val.value.str, MAX_NAME_LEN - 1);

    /* 参数3: 输出文件路径 */
    arg = vpi_scan(args_iter);
    if (arg == NULL) {
        vpi_printf("ERROR: Missing output file argument\n");
        return 0;
    }
    vpi_get_value(arg, &val);
    char output_file[MAX_NAME_LEN];
    strncpy(output_file, val.value.str, MAX_NAME_LEN - 1);
    output_file[MAX_NAME_LEN - 1] = '\0';

    /* 可选参数4: 独立 tick 周期 (>0 启用独立 tick 采样，0 为时钟上升沿采样) */
    tick_period = 0;
    checkpoint_interval = 1;
    sample_index = 0;

    arg = vpi_scan(args_iter);
    if (arg != NULL) {
        s_vpi_value int_val;
        int_val.format = vpiIntVal;
        vpi_get_value(arg, &int_val);
        tick_period = (PLI_INT64)int_val.value.integer;

        /* 可选参数5: checkpoint 间隔周期 (如 64) */
        arg = vpi_scan(args_iter);
        if (arg != NULL) {
            vpi_get_value(arg, &int_val);
            if (int_val.value.integer >= 1) {
                checkpoint_interval = int_val.value.integer;
            }
            /* 仅当 vpi_scan 尚未返回 NULL 时才手动释放迭代器 */
            vpi_free_object(args_iter);
        }
    }

    /* 打开输出文件 */
    trace_file = fopen(output_file, "w");
    if (!trace_file) {
        vpi_printf("ERROR: Cannot open trace file: %s\n", output_file);
        return 0;
    }

    /* 加载信号列表 */
    if (!load_signal_list(config_file)) {
        fclose(trace_file);
        trace_file = NULL;
        return 0;
    }

    /* 写入header */
    if (checkpoint_interval > 1 || tick_period > 0) {
        fprintf(trace_file, "$tick_period %lld\n", (long long)tick_period);
        fprintf(trace_file, "$checkpoint_interval %d\n", checkpoint_interval);
    }
    fprintf(trace_file, "$signals %d\n", num_signals);
    for (int i = 0; i < num_signals; i++) {
        if (checkpoint_interval > 1) {
            fprintf(trace_file, "%s %d %s\n", signal_names[i], signal_widths[i],
                    signal_is_latch[i] ? "latch" : "input");
        } else {
            fprintf(trace_file, "%s %d\n", signal_names[i], signal_widths[i]);
        }
    }
    fprintf(trace_file, "$end\n");
    fflush(trace_file);

    /* 仅在非独立 tick 模式下注册时钟边沿回调 */
    if (tick_period <= 0) {
        if (!register_clock_callbacks(clk_name)) {
            fclose(trace_file);
            trace_file = NULL;
            return 0;
        }
    } else {
        vpi_printf("Independent tick mode: tick_period=%lld, checkpoint_interval=%d\n",
                   (long long)tick_period, checkpoint_interval);
    }

    initialized = 1;
    pending_ro_sample = 0;
    vpi_printf("Trace collection initialized\n");

    /* 预约在 t=0 末尾 (cbReadOnlySynch) 采集初始稳定状态 */
    current_time = 0;
    schedule_readonly_sample();
    vpi_printf("Scheduled initial state sampling at t=0 (cbReadOnlySynch)\n");

    return 0;
}

/**
 * $trace_finish 系统任务
 */
static PLI_INT32 trace_finish_calltf(PLI_BYTE8* user_data) {
    (void)user_data;

    if (trace_file) {
        fclose(trace_file);
        trace_file = NULL;
    }

    vpi_printf("Trace collection finished. Total time: %lld\n", (long long)current_time);
    initialized = 0;

    return 0;
}

/**
 * 注册系统任务
 */
static void register_system_tasks(void) {
    s_vpi_systf_data tf_data;

    /* $trace_init */
    tf_data.type = vpiSysTask;
    tf_data.tfname = "$trace_init";
    tf_data.calltf = trace_init_calltf;
    tf_data.compiletf = NULL;
    tf_data.sizetf = NULL;
    tf_data.user_data = NULL;
    vpi_register_systf(&tf_data);

    /* $trace_finish */
    tf_data.tfname = "$trace_finish";
    tf_data.calltf = trace_finish_calltf;
    vpi_register_systf(&tf_data);
}

/**
 * VPI入口点
 */
void (*vlog_startup_routines[])(void) = {
    register_system_tasks,
    NULL
};
