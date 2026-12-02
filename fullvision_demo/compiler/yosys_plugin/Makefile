# Makefile for FullVision Yosys Plugin

# 查找yosys配置
YOSYS_CONFIG ?= yosys-config

# 编译选项
CXX = $(shell $(YOSYS_CONFIG) --cxx)
CXXFLAGS = $(shell $(YOSYS_CONFIG) --cxxflags) -fPIC
LDFLAGS = $(shell $(YOSYS_CONFIG) --ldflags)
LDLIBS = $(shell $(YOSYS_CONFIG) --ldlibs)
PLUGINS_DIR = $(shell $(YOSYS_CONFIG) --datdir)/plugins

# 目标
PLUGIN = signal_mapper.so
SOURCES = signal_mapper.cc multi_fpga_passes.cc

.PHONY: all clean install test

all: $(PLUGIN)

$(PLUGIN): $(SOURCES)
	$(CXX) $(CXXFLAGS) -shared -o $@ $^ $(LDFLAGS) $(LDLIBS)

clean:
	rm -f $(PLUGIN) *.d

install: $(PLUGIN)
	mkdir -p $(PLUGINS_DIR)
	cp $(PLUGIN) $(PLUGINS_DIR)/

# 测试插件
test: $(PLUGIN)
	@echo "Testing plugin loading..."
	yosys -m ./$(PLUGIN) -p "help record_rtl_signals"
	yosys -m ./$(PLUGIN) -p "help extract_memories"
	yosys -m ./$(PLUGIN) -p "help expose_latches"
	yosys -m ./$(PLUGIN) -p "help cut_blackboxes"
	yosys -m ./$(PLUGIN) -p "help write_signal_map"
	yosys -m ./$(PLUGIN) -p "help emit_elab_module_aigs"
	yosys -m ./$(PLUGIN) -p "help partition_split"
	@echo "Plugin test passed!"
