# machine

此类参考：[MicroPython machine class](https://docs.micropython.org/en/latest/library/machine.html) 

## 内存访问

### machine.mem8()

按字节读写内存上的地址

### machine.mem16()

按半字读写内存上的地址

### machine.mem32()

按字读写内存上的地址

### machine.mem_backup(region=0)

返回一个不受软复位影响的内存。当前只提供一个 backup mem，且仅不受软复位影响，硬复位和断电会清除状态

```python
# 有参调用和无参调用会返回同一块内存，虽然是不同的对象
backup_a = machine.mem_backup()
backup_b = machine.mem_backup(0)

# 这种调用会抛出异常 ValueError
backup_c = machine.mem_backup(1)
```

## 复位相关

### machine.reset()

硬件复位，要求效果相当于按下 RESET 按键

### machine.soft_reset()

软件复位

### machine.reset_cause()

获取复位原因

### machine.bootloader([value])

复位进入 Bootloader

## 中断相关

### machine.disable_irq()

全局关中断

### machine.enable_irq()

全局恢复中断

## 电源相关

### machine.freq()

返回以 Hz 为单位的 CPU 时钟频率。当前仅支持查询，不支持在运行时设置频率。

### machine.idle()

执行 `__WFI()` 进入等待中断状态，并在中断发生后继续执行。

### machine.lightsleep([time_ms])

### machine.deepsleep([time_ms])

看描述是进入更低功耗的状态，MCU 一般都有多级的低功耗设定，这个状态关掉的模块会更多

### machine.wake_reason()

获取唤醒原因。当前仅完成接口框架，在低功耗唤醒检测接入前返回 `machine.WAKE_UNKNOWN`。

## 其它功能

### machine.unique_id()

获取 MCU 的唯一 ID，并以 `bytes` 对象返回。

### machine.time_pulse_us(pin,pulse_level,timeout_us=1000000,/)

测量指定引脚上的脉冲时间，并返回脉冲持续时间（单位为微秒）

### machine.bitstream(pin,encoding,timing,data,/)

通过位拼接方式传输指定引脚的数据。编码参数用于指定比特的编码方式，而时序则是针对特定编码的时序规范。

### machine.rng()

使用 RSIP 硬件随机数生成器返回一个 24 位随机数。

---

API 完成情况。函数说明写在上方每个函数的标题下

| 函数                    | 状态 |
| ----------------------- | ---- |
| machine.mem8()          | ✅    |
| machine.mem16()         | ✅    |
| machine.mem32()         | ✅    |
| machine.mem_backup()    | ✅    |
| machine.reset()         | ✅    |
| machine.soft_reset()    | ✅    |
| machine.reset_cause()   | ✅    |
| machine.disable_irq()   | ✅    |
| machine.enable_irq()    | ✅    |
| machine.freq()          | ✅    |
| machine.idle()          | ✅    |
| machine.unique_id()     | ✅    |
| machine.rng()           | ✅    |

## class Pin

参考：[MicroPython class Pin](https://docs.micropython.org/en/latest/library/machine.Pin.html) 

需要检查原理图，有些 Pin 已经用来连接其它器件了，这些 Pin 不允许再操作。

验证方法：选几个 Pin，能正常用 Python 操作电平即可

### machine.Pin(id,mode=-1,pull=-1,*,value=None,drive=0,alt=-1)

参数：

- id: int、字符串或由端口号和引脚号组成的元组。RA8 上使用字符串时，比如 `'P006'`。仅放出部分可用 IO，可用 IO 在每个 boards 文件夹下的引脚复用表中，或通过 `help(Pin.board)` 和 `help(Pin.cpu)` 列出所有可用 Pin
- mode
    - Pin.IN: 配置为输入
    - Pin.OUT: 配置为输出
    - Pin.OPEN_DRAIN: 配置为开漏
    - Pin.ALT: 配置为复用功能
    - Pin.ALT_OPEN_DRAIN: 配置为复用开漏
    - Pin.ANALOG: 配置为模拟输入，在模拟输入模式下，不能设置 `pull`、`value`、`driver` 属性
- pull
    - None: 无上下拉
    - Pin.PULL_UP: 内部上拉
    - Pin.PULL_DOWN: 内部下拉
- value: 仅在 `Pin.OUT` 和 `Pin.OPEN_DRAIN` 模式下有效，用于设置引脚的初始输出值。使用 `True` 或者 `1` 来表示高，`False` 或者 `0` 来表示低
- drive: 设置引脚的输出驱动能力，可使用 `Pin.DRIVE_0`、`Pin.DRIVE_1`、`Pin.DRIVE_2`、`Pin.DRIVE_3`，分别对应 L、M、H、HH
- alt: 设置引脚的复用功能，仅在 `Pin.ALT` 和 `Pin.ALT_OPEN_DRAIN` 模式下有效，可用值由端口决定

### Pin.init(mode=-1,pull=-1,*,value=None,drive=0,alt=-1)

使用指定参数重新初始化引脚。未指定的参数保持原有状态，参数含义与构造函数相同。返回 `None`。

### Pin.value([x])

读取或设置引脚的数字电平：

- 不传入 `x` 时，读取引脚电平，低电平返回 `0`，高电平返回 `1`
- 传入 `x` 时，根据其布尔值设置输出电平：真值设置为 `1`，假值设置为 `0`，并返回 `None` 
- `x` 可以用 True 或者 1 表示高电平，用 False 或者 0 表示低电平

### Pin.__call__([x])

`Pin` 对象可直接调用，作用与 `Pin.value([x])` 相同，是快速读取或设置引脚电平的简写。

### Pin.on()

将引脚输出电平设置为 `1`。

### Pin.off()

将引脚输出电平设置为 `0`。

### Pin.irq(handler=None,trigger=Pin.IRQ_FALLING\|Pin.IRQ_RISING,*,priority=1,wake=None,hard=False)

配置引脚中断，并返回中断回调对象。

参数：

- handler: 中断触发时调用的函数。该函数必须接收一个参数，即触发中断的 `Pin` 对象；设置为 `None` 可禁用回调
- trigger: 中断触发条件，多个条件可以使用按位或组合
    - Pin.IRQ_FALLING: 下降沿触发
    - Pin.IRQ_RISING: 上升沿触发
    - Pin.IRQ_LOW_LEVEL: 低电平触发
    - Pin.IRQ_HIGH_LEVEL: 高电平触发
- priority: 中断优先级，可用范围由端口决定，数值越大优先级越高
- wake: 指定该中断可以从哪些低功耗模式唤醒系统，可使用 `machine.IDLE`、`machine.SLEEP`、`machine.DEEPSLEEP` 或它们的按位或组合
- hard: 为 `True` 时使用硬中断。硬中断延迟更低，但中断处理函数中不能分配内存；并非所有端口都支持此参数

当前 RA8P1 端口支持安全引脚使用的 IRQ0～IRQ19、IRQ21～IRQ31 通道，支持下降沿、上升沿、双边沿和低电平触发。当前 FSP ICU 驱动不支持高电平触发，使用 `Pin.IRQ_HIGH_LEVEL` 时抛出 `ValueError`。低功耗唤醒尚未实现，`wake` 仅支持 `None`，其它值抛出 `NotImplementedError`。

以下方法不属于 `Pin` 核心 API，仅部分端口提供。

### Pin.low()

将引脚输出电平设置为 `0`，作用与 `Pin.off()` 相同。

### Pin.high()

将引脚输出电平设置为 `1`，作用与 `Pin.on()` 相同。

### Pin.mode([mode])

读取或设置引脚模式，`mode` 参数含义与构造函数相同。

### Pin.pull([pull])

读取或设置引脚的上下拉状态，`pull` 参数含义与构造函数相同。

### Pin.drive([drive])

读取或设置引脚的输出驱动能力，`drive` 参数含义与构造函数相同。

### Pin.toggle()

翻转引脚的输出电平，即在 `0` 和 `1` 之间切换。

### Pin.board

包含以开发板丝印或原理图名称命名的引脚，例如 `Pin.board.LED`。可使用 `help(Pin.board)` 查看当前开发板提供的名称。

### Pin.cpu

包含以芯片数据手册名称命名的引脚，例如 `Pin.cpu.P006`。可使用 `help(Pin.cpu)` 查看当前芯片提供的名称。

### Pin 常量

- 引脚模式：`Pin.IN`、`Pin.OUT`、`Pin.OPEN_DRAIN`、`Pin.ALT`、`Pin.ALT_OPEN_DRAIN`、`Pin.ANALOG`
- 上下拉配置：`Pin.PULL_UP`、`Pin.PULL_DOWN`，不启用上下拉时使用 `None`
- 输出驱动能力：`Pin.DRIVE_0`、`Pin.DRIVE_1`、`Pin.DRIVE_2` 等，端口可能提供更多等级
- 中断触发类型：`Pin.IRQ_FALLING`、`Pin.IRQ_RISING`、`Pin.IRQ_LOW_LEVEL`、`Pin.IRQ_HIGH_LEVEL`

---

API 完成情况。函数说明写在上方每个函数的标题下

状态说明：✅ 已实现并验证；🟡 部分实现或尚待板端验证；❌ 未实现。

| 函数或属性       | 状态 |
| ---------------- | ---- |
| machine.Pin()    | ✅    |
| Pin.init()       | ✅    |
| Pin.value()      | ✅    |
| Pin.__call__()   | ✅    |
| Pin.on()         | ✅    |
| Pin.off()        | ✅    |
| Pin.irq()        | ✅    |
| Pin.low()        | ✅    |
| Pin.high()       | ✅    |
| Pin.mode()       | ✅    |
| Pin.pull()       | ✅    |
| Pin.drive()      | ✅    |
| Pin.toggle()     | ✅    |
| Pin.board        | ✅    |
| Pin.cpu          | ✅    |

## class SPI

参考：[MicroPython class SPI](https://docs.micropython.org/en/latest/library/machine.SPI.html)

SPI 是由控制器驱动的同步串行通信协议。总线通常包含 `SCK`、`MOSI` 和 `MISO` 三根信号线。多个设备可以共用同一总线，但每个设备需要独立的 `CS` 片选信号。片选信号可以由用户通过 `machine.Pin` 手动控制，也可以通过硬件 SPI 的可选 `cs` 参数自动控制。

RA8P1 有 2 个 SPI 和 9 个 SCI（SCI9 已被 REPL 占用），对 Python 代码来说，先从专用的 SPI 开始分配资源，然后再到 SCI。需要注意看原理图，不要影响到其它板子已经连接的器件，如果某个外设会影响到现有连接，则对应的外设不允许 Python 调用。对 SCI 来说还需要注意与 IIC、UART 的共享。

验证方式：需要与另一个板子进行通信，或者开多个外设，互相传数据

### machine.SPI(id,...)

创建指定硬件总线上的 SPI 对象。

参数：

- id: SPI 外设编号，可用值由端口和硬件决定，通常使用 `0`、`1` 等编号
- 其它参数: 与 `SPI.init()` 的初始化参数相同

未传入其它参数时，只创建 SPI 对象而不重新初始化总线，保留该总线上一次初始化后的配置。

### machine.SoftSPI(baudrate=500000,*,polarity=0,phase=0,bits=8,firstbit=SoftSPI.MSB,sck=None,mosi=None,miso=None)

创建并初始化软件 SPI 对象。软件 SPI 通过 GPIO 模拟时序，可以使用任意合适的引脚，但效率通常低于硬件 SPI。

参数含义与 `SPI.init()` 相同，通常至少需要指定 `sck`、`mosi` 和 `miso`。

### SPI.init(baudrate=1000000,*,polarity=0,phase=0,bits=8,firstbit=SPI.MSB,sck=None,mosi=None,miso=None,cs=None,pins=(SCK,MOSI,MISO))

使用指定参数初始化 SPI 总线。

参数：

- baudrate: SCK 时钟频率，单位为 Hz。硬件实际产生的频率可能低于请求值
- polarity: 时钟极性，可取 `0` 或 `1`，表示 SCK 空闲时的电平
- phase: 时钟相位，可取 `0` 或 `1`，分别表示在第一个或第二个时钟边沿采样数据
- bits: 每次传输的数据位宽，所有硬件至少应支持 `8`
- firstbit: 数据位传输顺序，可取 `SPI.MSB` 或 `SPI.LSB`
- sck: 用作 SPI 时钟信号的 `machine.Pin` 对象
- mosi: 用作控制器输出、外设输入信号的 `machine.Pin` 对象
- miso: 用作控制器输入、外设输出信号的 `machine.Pin` 对象
- cs: 可选的低电平有效片选引脚。传入 `machine.Pin` 时，每次 SPI 传输前自动拉低 CS，传输完成或出错后自动拉高 CS；显式传入 `None` 时关闭自动 CS；在 `init()` 中省略该参数时保留当前 CS 配置
- pins: WiPy 端口使用的 `(SCK, MOSI, MISO)` 引脚元组，用于替代 `sck`、`mosi` 和 `miso` 参数

硬件 SPI 可使用的引脚通常由外设固定，部分硬件可能提供几组可选引脚；软件 SPI 可以使用任意合适的引脚。

### SPI.deinit()

关闭 SPI 总线。

### SPI.read(nbytes,write=0x00)

读取 `nbytes` 个字节。读取期间，每接收一个字节都会发送一次 `write` 指定的字节。返回包含接收数据的 `bytes` 对象。

### SPI.readinto(buf,write=0x00)

将接收的数据写入 `buf`，读取长度由缓冲区长度决定。读取期间持续发送 `write` 指定的字节。返回 `None`。

### SPI.write(buf)

发送 `buf` 中的数据。返回 `None`。

### SPI.write_readinto(write_buf,read_buf)

发送 `write_buf` 中的数据，同时将接收的数据写入 `read_buf`。两个缓冲区可以是同一个对象，也可以是不同对象，但长度必须相同。返回 `None`。

### SPI 常量

- `SPI.MSB`、`SoftSPI.MSB`: 最高有效位先传输
- `SPI.LSB`、`SoftSPI.LSB`: 最低有效位先传输
- `SPI.CONTROLLER`: 将 SPI 总线配置为控制器，仅 WiPy 端口使用

---

API 完成情况。函数说明写在上方每个函数的标题下

| 函数或常量                 | 状态 |
| -------------------------- | ---- |
| machine.SPI()              | ✅    |
| machine.SoftSPI()          | ✅    |
| SPI.init()                 | ✅    |
| SPI.deinit()               | ✅    |
| SPI.read()                 | ✅    |
| SPI.readinto()             | ✅    |
| SPI.write()                | ✅    |
| SPI.write_readinto()       | ✅    |
| SPI.MSB                    | ✅    |
| SPI.LSB                    | ✅    |


### 注意

1. RA8P1 端口不支持 `pins=(SCK, MOSI, MISO)` 参数。如需指定 SPI 引脚，必须同时使用 `sck=...`、`mosi=...` 和 `miso=...` 分别指定三个引脚；不能只指定其中一个或两个。三个参数全部省略时使用板级默认引脚；全部指定时，端口会检查它们是否属于同一 SPI 通道和同一复用组。

## class I2C

参考：[MicroPython class I2C](https://docs.micropython.org/en/latest/library/machine.I2C.html)

I2C 是一种双线串行通信协议，由时钟线 `SCL` 和数据线 `SDA` 组成。`SCL` 和 `SDA` 均需要连接上拉电阻，常见阻值为 1～10 kΩ。

RA8P1 有 2 个 IIC（IIC0 已连接板子上其它器件，不允许 Python 调用） 和 9 个 SCI（SCI9 已被 REPL 占用），对 Python 代码来说，先从专用的 SPI 开始分配资源，然后再到 SCI。需要注意看原理图，不要影响到其它板子已经连接的器件，如果某个外设会影响到现有连接，则对应的外设不允许 Python 调用。对 SCI 来说还需要注意与 SPI、UART 的共享。

验证方式：需要另一个板子来互相通信，或者开多个外设互相通信

### machine.I2C(id,*,scl=None,sda=None,freq=400000,timeout=50000)

创建并返回指定硬件总线上的 I2C 对象。

参数：

- id: 当前支持 `I2C(1)` 和 `I2C(2)`
- scl: 用作 SCL 时钟线的 `machine.Pin` 对象，可省略并使用当前通道默认引脚
- sda: 用作 SDA 数据线的 `machine.Pin` 对象，可省略并使用当前通道默认引脚
- freq: SCL 的最大时钟频率，单位为 Hz，当前硬件实现支持到 `1 MHz`
- timeout: I2C 事务允许使用的最长时间，单位为微秒，默认 `50000 us`

当前默认引脚：

- `I2C(1)`：`SCL=P512`、`SDA=P511`
- `I2C(2)`：`SCL=P515`、`SDA=P514`

显式指定 `scl` 和 `sda` 时必须同时提供，两根引脚必须属于同一个 IIC 通道和同一组复用引脚；引脚会通过板级 AF 表校验，并进行占用管理。`timeout` 在底层传输前向上取整转换为毫秒。

### machine.SoftI2C(scl,sda,*,freq=400000,timeout=50000)

创建并初始化软件 I2C 对象。软件 I2C 通过 GPIO 模拟时序，可以使用任意合适的引脚，但效率通常低于硬件 I2C。

参数：

- scl: 用作 SCL 时钟线的 `machine.Pin` 对象
- sda: 用作 SDA 数据线的 `machine.Pin` 对象
- freq: SCL 的最大时钟频率，单位为 Hz
- timeout: 等待时钟拉伸的最长时间，单位为微秒。超时后抛出 `OSError(ETIMEDOUT)` 异常

### I2C.init(scl=None,sda=None,*,freq=None,timeout=None)

重新初始化 I2C 总线。未提供的参数保持当前配置。

参数：

- scl: 用作 SCL 时钟线的 `machine.Pin` 对象；修改引脚时必须与 `sda` 同时提供
- sda: 用作 SDA 数据线的 `machine.Pin` 对象；修改引脚时必须与 `scl` 同时提供
- freq: SCL 时钟频率，单位为 Hz。硬件实际产生的频率可能低于请求值
- timeout: I2C 事务超时时间，单位为微秒

重新初始化时先校验引脚和频率是否可用，再关闭当前 IIC 实例并释放原 SCL/SDA，随后占用新引脚并重新打开硬件 IIC。频率校验失败时保留原配置和已打开的实例。

### I2C.deinit()

关闭 I2C 总线并释放当前 SCL/SDA 引脚。`deinit()` 后继续调用读写接口会返回 `ENODEV`；再次调用 `init()` 可重新启用该 I2C 对象。

### I2C.scan()

扫描 `0x08` 到 `0x77` 范围内的 7 位 I2C 地址，返回所有响应设备的地址列表。

以下原始总线操作仅由 `machine.SoftI2C` 提供，可组合实现自定义 I2C 事务。

### I2C.start()

在总线上产生 START 起始条件，即 SCL 为高电平时 SDA 从高电平变为低电平。

### I2C.stop()

在总线上产生 STOP 停止条件，即 SCL 为高电平时 SDA 从低电平变为高电平。

### I2C.readinto(buf,nack=True,/)

从总线读取数据并写入 `buf`，读取长度由缓冲区长度决定。除最后一个字节外，每个字节接收后都会发送 ACK；最后一个字节接收后，根据 `nack` 发送 NACK 或 ACK。

### I2C.write(buf)

向总线发送 `buf` 中的数据，并检查每个字节对应的 ACK。收到 NACK 后停止发送剩余字节，返回收到的 ACK 数量。

以下方法用于与指定地址的 I2C 设备进行标准读写操作。

硬件 I2C 在 `stop=False` 后仅支持继续访问同一设备地址。若下一次访问换了地址，会先中止待续事务，再抛出 `OSError(EBUSY)`；捕获异常后可重新访问新地址。设备地址未应答返回 `ENODEV`，总线忙或仲裁丢失返回 `EBUSY`，硬件或软件超时返回 `ETIMEDOUT`。

数据字节收到 NACK 时，`writeto()` 和 `writevto()` 返回已收到 ACK 的数据字节数，不包含设备地址。当前 FSP 在 NACK 后会结束事务，即使此前指定了 `stop=False`。

### I2C.readfrom(addr,nbytes,stop=True,/)

当前硬件 I2C 要求读取长度大于零，零长度读取抛出 `OSError(EINVAL)`。此限制也适用于空缓冲区读取和零长度寄存器读取。

从地址为 `addr` 的设备读取 `nbytes` 个字节。`stop` 为 `True` 时在传输结束后产生 STOP 条件。返回包含接收数据的 `bytes` 对象。

### I2C.readfrom_into(addr,buf,stop=True,/)

从地址为 `addr` 的设备读取数据并写入 `buf`，读取长度由缓冲区长度决定。`stop` 为 `True` 时在传输结束后产生 STOP 条件。返回 `None`。

### I2C.writeto(addr,buf,stop=True,/)

向地址为 `addr` 的设备发送 `buf` 中的数据。收到 NACK 后停止发送剩余字节；`stop` 为 `True` 时，无论是否收到 NACK，都会在传输结束后产生 STOP 条件。返回收到的 ACK 数量。

### I2C.writevto(addr,vector,stop=True,/)

向地址为 `addr` 的设备依次发送 `vector` 中多个缓冲区的数据，设备地址只发送一次。`vector` 应为由缓冲区对象组成的元组或列表，其中可以包含长度为零的对象。收到 NACK 后停止发送剩余内容，返回收到的 ACK 数量。

以下方法用于访问具有寄存器或存储器地址的 I2C 设备。

寄存器地址或写入数据未完整得到 ACK 时抛出 `OSError(EIO)`，不会把部分传输当作成功。

### I2C.readfrom_mem(addr,memaddr,nbytes,*,addrsize=8)

从地址为 `addr` 的设备中读取数据，从内部地址 `memaddr` 开始读取 `nbytes` 个字节。`addrsize` 指定内部地址的位数。返回包含接收数据的 `bytes` 对象。

### I2C.readfrom_mem_into(addr,memaddr,buf,*,addrsize=8)

从地址为 `addr` 的设备内部地址 `memaddr` 开始读取数据，并写入 `buf`。读取长度由缓冲区长度决定，`addrsize` 指定内部地址的位数。返回 `None`。

### I2C.writeto_mem(addr,memaddr,buf,*,addrsize=8)

从地址为 `addr` 的设备内部地址 `memaddr` 开始写入 `buf` 中的数据。`addrsize` 指定内部地址的位数。返回 `None`。

---

API 完成情况。函数说明写在上方每个函数的标题下

| 函数                       | 状态 |
| -------------------------- | ---- |
| machine.I2C()              | ✅    |
| I2C.init()                 | ✅    |
| I2C.deinit()               | ✅    |
| I2C.readfrom()             | ✅    |
| I2C.readfrom_into()        | ✅    |
| I2C.writeto()              | ✅    |
| I2C.writevto()             | ✅    |
| I2C.readfrom_mem()         | ✅    |
| I2C.readfrom_mem_into()    | ✅    |
| I2C.writeto_mem()          | ✅    |

## class UART

RA8P1 的 UART 全部由 SCI 实现，共有 SCI0 到 SCI9 共 10 个 SCI 通道，其中 SCI9 已被 REPL 占用。使用前必须检查开发板原理图，避免影响板上已经连接的器件；如果某个 SCI 通道或其引脚会影响现有连接，则该外设不允许由 Python 调用。SCI 通道还与 SPI、IIC 功能共享，同一个 SCI 通道在同一时间只能配置为 UART、SPI 或 IIC 中的一种模式。

参考：[MicroPython class UART](https://docs.micropython.org/en/latest/library/machine.UART.html)

UART 用于实现异步全双工串行通信，通常使用 `TX` 和 `RX` 两根信号线。UART 对象同时也是 Stream 对象，可以使用标准的流读取和写入方法。

### machine.UART(id,...)

创建指定编号的 UART 对象。

参数：

- id: UART 编号。对于 RA8P1，该编号对应可用于 UART 的 SCI 通道
- 其它参数: 与 `UART.init()` 的初始化参数相同

### UART.init(baudrate=9600,bits=8,parity=None,stop=1,*,...)

使用指定参数初始化或重新配置 UART。可以多次调用 `init()`，在不释放对象的情况下修改 UART 配置。

参数：

- baudrate: 通信波特率
- bits: 每个字符的数据位数，常见值为 `7`、`8` 或 `9`，实际支持范围由端口决定
- parity: 奇偶校验。`None` 表示无校验，`0` 表示偶校验，`1` 表示奇校验
- stop: 停止位数量，通常为 `1` 或 `2`
- tx: 用作 TX 信号的 `machine.Pin` 对象
- rx: 用作 RX 信号的 `machine.Pin` 对象
- rts: 用作 RTS 硬件流控制输出的 `machine.Pin` 对象
- cts: 用作 CTS 硬件流控制输入的 `machine.Pin` 对象
- txbuf: 发送缓冲区的字符数量
- rxbuf: 接收缓冲区的字符数量
- timeout: 等待第一个字符的最长时间，单位为毫秒
- timeout_char: 等待相邻字符的最长时间，单位为毫秒
- invert: 指定需要反相的信号，可以使用 `UART.INV_TX`、`UART.INV_RX` 或它们的按位或组合
- flow: 指定硬件流控制信号，可以使用 `UART.RTS`、`UART.CTS` 或它们的按位或组合；设置为 `0` 时禁用硬件流控制

可用的 SCI 通道、引脚、数据位数、流控制和反相功能由具体芯片及开发板配置决定。

### UART.deinit()

关闭 UART。调用后不能对同一个对象再次调用 `init()`，如需重新使用该 UART，应重新创建一个 UART 对象。

### UART.any()

返回当前无需阻塞即可读取的字符数量。没有可读字符时返回 `0`；有数据时返回正整数，但该值可能只返回 `1`，即使缓冲区中还有更多字符。

### UART.read([nbytes])

读取 UART 数据。指定 `nbytes` 时最多读取该数量的字节；未指定时尽可能读取当前可用的数据。返回包含接收数据的 `bytes` 对象，等待超时时返回 `None`。

### UART.readinto(buf[,nbytes])

读取 UART 数据并写入 `buf`。指定 `nbytes` 时最多读取该数量的字节；未指定时最多读取 `len(buf)` 个字节。返回实际读取的字节数，等待超时时返回 `None`。

### UART.readline()

读取一行数据，通常在读取到换行符时结束。返回读取到的字节数据，等待超时时返回 `None`。

### UART.write(buf)

发送 `buf` 中的数据。返回实际发送的字节数，等待超时时可能返回 `None`。

### UART.sendbreak()

发送 Break 条件，使 TX 信号保持低电平，持续时间长于正常发送一个字符所需的时间。

### UART.flush()

等待所有待发送数据发送完成。等待超时时抛出异常。

### UART.txdone()

检查发送是否完成。没有正在进行的发送或全部数据已经发送时返回 `True`，否则返回 `False`。

### UART.irq(handler=None,trigger=0,hard=False)

配置 UART 中断回调，并返回中断对象。

参数：

- handler: 中断触发时调用的函数。该函数必须接收一个参数，即触发中断的 `UART` 对象；设置为 `None` 可禁用回调
- trigger: 中断触发条件，多个条件可以使用按位或组合
    - UART.IRQ_RXIDLE: 接收到至少一个字符后，RX 信号进入空闲状态时触发
    - UART.IRQ_RX: 每接收到一个字符时触发
    - UART.IRQ_TXIDLE: 最后一个或最后几个字符正在发送或已经发送时触发
    - UART.IRQ_BREAK: RX 检测到 Break 条件时触发
- hard: 为 `True` 时使用硬中断。硬中断延迟更低，但中断处理函数中不能分配内存

具体可用的中断触发条件由端口和硬件决定。

### UART 常量

- 硬件流控制：`UART.RTS`、`UART.CTS`
- 信号反相：`UART.INV_TX`、`UART.INV_RX`
- 中断触发条件：`UART.IRQ_RXIDLE`、`UART.IRQ_RX`、`UART.IRQ_TXIDLE`、`UART.IRQ_BREAK`

---

API 完成情况。函数说明写在上方每个函数的标题下

| 函数或常量            | 状态 |
| --------------------- | ---- |
| machine.UART()        | ✅    |
| UART.init()           | ✅    |
| UART.deinit()         | ✅    |
| UART.any()            | ✅    |
| UART.read()           | ✅    |
| UART.readinto()       | ✅    |
| UART.readline()       | ✅    |
| UART.write()          | ✅    |
| UART.flush()          | ✅    |
| UART.txdone()         | ✅    |


# 屏幕与摄像头 Python 接口

## 屏幕：machine.LCD

```python
LCD(model)                             # 按型号创建并初始化屏幕对象
LCD("tfp410")                          # TFP410 HDMI
LCD("st7796u_mipi")                    # ST7796U MIPI DSI
LCD("st7796u_spi")                     # ST7796U SPI
# 兼容旧名称 "hdmi"、"mipi"、"spi"，新代码推荐使用型号名称

lcd.fill(color)                        # 全屏填充指定颜色
lcd.pixel(x, y, color)                 # 设置指定位置的像素颜色
lcd.hline(x, y, width, color)           # 绘制水平线
lcd.vline(x, y, height, color)          # 绘制垂直线
lcd.line(x1, y1, x2, y2, color)         # 绘制两点之间的直线
lcd.rect(x, y, width, height, color, fill=False)          # 绘制矩形，fill 控制是否填充
lcd.ellipse(cx, cy, xr, yr, color, fill=False, mask=15)   # 绘制椭圆，mask 选择绘制的象限
lcd.poly(x, y, coordinates, color, fill=False)           # 绘制多边形，coordinates 为顶点坐标数组
lcd.text(text, x, y, color)            # 在指定位置绘制文字
lcd.deinit()                          # 释放屏幕资源
```

### HDMI / MIPI 帧缓冲接口

```python
lcd.pixel(x, y)                        # 读取帧缓冲中指定位置的像素颜色
```

rect()、ellipse()、poly() 的可选参数按位置传入。

### SPI 屏幕初始化与资源释放

```python
from machine import LCD

lcd = LCD("st7796u_spi")
lcd.fill(0xF800)
lcd.deinit()

lcd = LCD("st7796u_spi")
lcd.fill(0x07E0)
lcd.deinit()
```

## 摄像头：machine.Camera

```python
Camera()                              # 创建默认 OV5640 摄像头对象，不启动采集
Camera("ov5640")                       # 选择 DVP 的 OV5640 型号
Camera("ov7725")                       # 选择 DVP 的 OV7725 型号
# MIPI 采集固定使用 OV5640；双路推荐 DVP OV7725 + MIPI OV5640

Camera.DVP                            # DVP 摄像头接口常量
Camera.MIPI                           # MIPI CSI 摄像头接口常量

cam.init()                            # 启动 DVP 后台 HDMI 预览，与 start() 相同
cam.start()                           # 启动 DVP 后台 HDMI 预览
cam.start_mipi()                       # 启动 MIPI 单路采集，不自动显示
cam.start_dual()                       # 启动 DVP 和 MIPI 双路采集，不自动显示
cam.stop()                            # 停止摄像头并释放资源
cam.deinit()                          # 停止摄像头并释放资源，与 stop() 相同
cam.is_running()                      # 查询摄像头是否正在运行
cam.last_error()                      # 获取最近记录的底层错误码

cam.configure(*, width=当前值, height=当前值, fps=当前值, interface=Camera.DVP)
# 启动采集前配置宽度、高度和帧率；省略的配置项保持原值
# fps=0 使用驱动默认帧率策略
# 板级默认：DVP 640x480，MIPI 1024x600

cam.fps(interface=Camera.DVP, *, measured=True, interval_ms=1000)
# 查询帧率；measured=True 时按指定时长实测，False 时查询配置帧率

cam.snapshot()                        # 从 DVP 后台预览拍照，返回图像对象
cam.snapshot(interface)               # 从双路或 MIPI 单路采集拍照，返回图像对象、宽、高和格式
cam.show()                            # 默认将 MIPI 图像显示到 HDMI
cam.show(Camera.DVP)                  # 双路采集时将 DVP 图像显示到 HDMI（位置参数）
cam.show(Camera.MIPI)                 # 将 MIPI 图像显示到 HDMI（位置参数）
cam.show_dual()                       # 双路图像显示到 HDMI；OV7725 双路零拷贝持续刷新
cam.mipi_status()                     # 获取 MIPI 接收、帧计数和硬件诊断状态
```

### 双摄像头启动示例（DVP OV7725 + MIPI OV5640）

```python
from machine import Camera

cam = Camera("ov7725")
cam.start_dual()
cam.show_dual()

print(cam.fps(Camera.DVP))
print(cam.fps(Camera.MIPI))
print(cam.mipi_status()["vin_preclip_v_err"])
```

双路显示内部自动初始化 TFP410 HDMI，无需提前创建 LCD 对象。首次 show_dual() 会补足采集启动后的 1 秒等待时间。

## 图像对象：CameraFrame（snapshot 返回）

```python
frame.size()                          # 获取图像数据的总字节数
frame.readinto(buffer, offset=0)       # 从指定字节偏移读取到缓冲区，返回实际读取字节数
frame.release()                       # 释放图像占用的内存
frame.__del__()                       # 垃圾回收时释放图像内存的清理接口
```
