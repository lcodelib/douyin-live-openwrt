# douyin-live-c

面向嵌入式设备和普通 Linux 主机的抖音直播弹幕采集程序。程序用 C 实现，连接指定直播间后接收弹幕和礼物，提供本地网页配置，并可通过 UART 语音模块自动播报。

当前支持：

- 按房间号或直播间链接连接抖音直播
- 打印弹幕、礼物，并在网页上实时查看
- 按用户等级、重复弹幕、仅礼物进行过滤
- 可选登录 Cookie，提高连接稳定性
- 通过 VTX316 一类 UART 语音合成模块播报“某某说……” / “某某送出了……”
- 本机编译，以及 MT7628 OpenWrt、旧版 OpenWrt 15.05、RV1103 交叉编译
- OpenWrt 开机自启安装脚本

配置页面默认监听 `8888` 端口。

## 目录结构

```text
.
├── Makefile                 本机与交叉编译入口
├── README.md
├── douyin-live.conf.example 配置示例，不含登录信息
├── src/                     程序源码
│   ├── main.c               进房、签名、WebSocket 收弹幕、重连
│   ├── http.c / http.h      HTTPS 请求与 ttwid 提取
│   ├── ws.c / ws.h          WSS 连接，支持 HTTP/HTTPS 代理
│   ├── pb.c / pb.h          抖音直播 protobuf 解析
│   ├── sign.c / sign.h      用 QuickJS 计算 X-Bogus
│   ├── sign_embed.c         内置签名脚本
│   ├── service.c / service.h 配置、过滤、网页服务
│   ├── voice.c / voice.h    语音模块串口队列与播报
│   ├── gbk_table.c / .h     UTF-8 转 GBK
│   └── cc15_compat.c        OpenWrt 15.05 兼容
├── tools/
│   ├── embed_sign.py        把 sign.js 编进 sign_embed.c
│   └── gen_gbk.py           生成 GBK 转换表
├── openwrt/                 OpenWrt 21.02 安装文件
│   ├── install.sh
│   ├── douyin-live.init
│   └── douyin-live.conf
├── openwrt-cc15/            OpenWrt 15.05 安装文件
└── third_party/
    ├── quickjs/             签名脚本运行环境
    ├── gcc48-compat/        旧编译器兼容头
    └── uclibc-compat/       uClibc 兼容头
```

本地实际运行时使用的 `douyin-live.conf` 不会进入仓库，因为其中可能包含登录 Cookie。

## 工作流程

1. 读取当前目录的 `douyin-live.conf`，启动 `8888` 配置页。
2. 打开 `https://live.douyin.com/<房间号>`，获取 `ttwid`，并判断是否已登录。
3. 调用进房接口拿到真实 `room_id`、主播名、标题和开播状态。
4. 若未开播，每 10 秒重试一次。
5. 拉取弹幕游标，计算签名，连接 `wss://.../webcast/im/push/v2/`。
6. 解析 gzip + protobuf 消息，处理弹幕和礼物。
7. 通过过滤后写入网页列表；若已配置语音串口且开启自动播报，则送入播报队列。
8. 连接断开后按退避时间重连；房间号或 Cookie 变更会立即切换。

心跳大约每 5 秒发送一次。服务端要求 ACK 时，程序会自动回复。

## 依赖

本机编译需要：

- `gcc`
- `make`
- `python3`，仅在重新生成 `sign_embed.c` 或 `gbk_table.c` 时需要
- `libcurl`
- `libssl` / `libcrypto`
- `zlib`
- `pthread`

Debian / Ubuntu 示例：

```sh
sudo apt-get update
sudo apt-get install -y build-essential python3 libcurl4-openssl-dev libssl-dev zlib1g-dev
```

运行时还需要系统 CA 证书。若找不到 CA 文件，程序会在证书校验失败后改为不校验证书并重试。

访问抖音如果需要代理，可设置环境变量：

```sh
export https_proxy=http://127.0.0.1:8888
export HTTPS_PROXY=http://127.0.0.1:8888
```

WebSocket 连接会读取 `https_proxy` / `HTTPS_PROXY` / `http_proxy` / `HTTP_PROXY`。

## 编译

### 本机

```sh
make
```

生成可执行文件 `douyin-live`。

如需从外部 `sign.js` 重新生成内置脚本：

```sh
python3 tools/embed_sign.py /path/to/sign.js src/sign_embed.c
python3 tools/gen_gbk.py src/gbk_table.c src/gbk_table.h
make
```

仓库已包含生成后的 `src/sign_embed.c` 和 `src/gbk_table.c`，普通编译不必重新生成。

### 交叉编译

`Makefile` 中的工具链路径按当前开发机编写，换机器后需要改这些变量：

| 目标 | 命令 | 产物 | 说明 |
| --- | --- | --- | --- |
| 本机 x86_64 | `make` | `douyin-live` | 动态链接系统 libcurl / OpenSSL / zlib |
| MT7628 OpenWrt 21.02 | `make mt7628` | `douyin-live-mt7628` | musl，mipsel |
| MT7628 OpenWrt 15.05 | `make cc1505` | `douyin-live-cc1505` | uClibc，gcc 4.8 |
| RV1103 / Luckfox | `make rv1103` | `douyin-live-rv1103` | uClibc，ARM |

交叉编译前需要准备对应 SDK，以及已经编好的静态库：

- `third_party/curl-mips`、`third_party/mips-prefix`
- `third_party/curl-cc15`、`third_party/cc15-prefix`
- `third_party/curl-arm`、`third_party/zlib-arm`

这些目录默认不纳入仓库。清理：

```sh
make clean
```

## 运行

把示例配置复制为实际配置：

```sh
cp douyin-live.conf.example douyin-live.conf
```

编辑 `douyin-live.conf`，至少填写房间号。然后在配置文件所在目录启动：

```sh
./douyin-live
```

也可以临时指定房间号和签名脚本：

```sh
./douyin-live 房间号
./douyin-live 房间号 /path/to/sign.js
DOUYIN_SIGN_JS=/path/to/sign.js ./douyin-live 房间号
```

查找签名脚本的顺序：

1. 环境变量 `DOUYIN_SIGN_JS`
2. 命令行第 2 个参数
3. 编译时默认路径
4. 内置 `sign_embed.c`

启动成功后：

- 终端打印连接状态、弹幕和礼物
- 浏览器打开 `http://<设备IP>:8888/` 进行配置

未配置房间时，程序会等待网页填写，不会退出。

## 配置文件

程序只读取**当前工作目录**下的 `douyin-live.conf`。OpenWrt 服务会先 `cd /etc/douyin-live` 再启动。

| 键 | 默认 | 说明 |
| --- | --- | --- |
| `room` | 空 | 房间号。也可填 `https://live.douyin.com/房间号`，程序只提取数字 |
| `min_level` | `0` | 最低用户等级，低于该等级的弹幕和礼物会被丢弃 |
| `dedupe` | `0` | `1` 时过滤同一人重复发送的相同弹幕。礼物不去重 |
| `gift_only` | `0` | `1` 时只保留礼物 |
| `tty` | 空 | 语音模块串口。留空则不播报 |
| `baud` | `115200` | 仅接受 `9600`、`57600`、`115200`、`460800` |
| `auto_speak` | `1` | `1` 自动播报，`0` 关闭 |
| `cookie` | 空 | 浏览器登录后的完整 Cookie。可带或不带 `Cookie:` 前缀 |

网页保存后会立刻写回该文件。Cookie 变更或房间号变更会清空当前弹幕列表和播报队列，并重新连接。

游客模式可以工作，但更容易遇到签名失败或设备拦截。需要更稳时，把已登录浏览器里 `live.douyin.com` 的 Cookie 整段粘贴到配置页。

## 网页与接口

配置页：`http://<设备IP>:8888/`

页面可设置房间号、最低等级、去重、仅礼物、Cookie，并开关自动播报。弹幕列表大约每 2 秒刷新一次，最多保留最近 40 条。

| 方法 | 路径 | 说明 |
| --- | --- | --- |
| `GET` | `/` | 配置页 |
| `POST` | `/` | 保存房间、过滤条件和 Cookie，成功后跳回 `/` |
| `GET` | `/speak` | 纯文本弹幕列表。第 1 行是状态，第 2 行是最新播报序号，其后每行是 `序号<TAB>文本` |
| `GET` | `/log` | HTML 片段形式的弹幕列表 |
| `GET` | `/voice` | 返回 `1` 或 `0`，表示自动播报是否开启 |
| `POST` | `/voice` | 表单字段 `on=1` 或 `on=0`，切换自动播报 |

播报文案规则：

- 弹幕：`昵称说内容`
- 礼物：`昵称送出了礼物名`
- 连续重复字符最多保留 3 个
- 连续重复的 `[表情]` 只保留 1 个

同一人连续送出同一种礼物时，页面会更新原行数量；数量升高不会重复播报。

## 语音模块

程序按常见 UART 语音合成模块协议发送数据，帧格式为：

```text
FD + 数据区长度高字节 + 数据区长度低字节 + 01 + 01 + GBK文本
```

含义：

- 帧头固定 `0xFD`
- 长度 = GBK 文本字节数 + 2
- 命令字 `0x01` 表示合成播放
- 编码 `0x01` 表示 GBK
- 单句最长按 4000 字节截断

模块侧建议：

- 默认波特率 `115200`，8 数据位，无校验，1 停止位
- 主机 `TX` 接模块 `RX`，主机 `RX` 接模块 `TX`，必须共地
- 模块 IO 多为 3.3V，5V TTL 需要电平匹配
- 不要把主机 `TX` 和 `RX` 短接，否则会把发出去的数据原样收回来

程序会读取模块回传：

| 回传 | 含义 |
| --- | --- |
| `0x4A` | 初始化或唤醒成功 |
| `0x41` | 命令接收成功 |
| `0x45` | 命令帧错误 |
| `0x4E` | 正在播音 |
| `0x4F` | 空闲或播报结束 |

如果模块有回传，程序会等到空闲再发下一句；如果没有回传，则按句子长度估算等待时间，避免后一句打断前一句。播报在独立线程中排队执行。

手工测试连通性时，可向串口发送忙闲查询：

```text
FD 00 01 21
```

空闲应回 `4F`，播音中应回 `4E`。

## OpenWrt 部署

### 21.02

1. 编译 `make mt7628`，把产物改名为 `douyin-live`。
2. 与 `openwrt/` 目录中的 `install.sh`、`douyin-live.init`、`douyin-live.conf` 放在同一目录。
3. 上传到路由器，例如 `/tmp/douyin-live-openwrt/`。
4. 执行：

```sh
sh /tmp/douyin-live-openwrt/install.sh
```

安装结果：

- 程序：`/usr/bin/douyin-live`
- 配置：`/etc/douyin-live/douyin-live.conf`
- 服务：`/etc/init.d/douyin-live`，已 enable 并启动
- 配置页：`http://路由器IP:8888/`

常用命令：

```sh
/etc/init.d/douyin-live start
/etc/init.d/douyin-live stop
/etc/init.d/douyin-live restart
logread | grep douyin-live
```

### 15.05

使用 `make cc1505` 和 `openwrt-cc15/` 目录，步骤相同。这一版 init 脚本同样走 procd，但日志参数更少。

路由器若使用 USB 转串口，需要安装对应驱动，例如：

```sh
opkg update
opkg install kmod-usb-serial-ch341
# 或 kmod-usb-serial-cp210x / kmod-usb-serial-ftdi
ls /dev/ttyUSB*
```

然后把配置里的 `tty` 改成实际设备名。`/dev/ttyS0` 常常是系统控制台，不要占用。

## 命令行输出示例

```text
弹幕服务已启动，配置文件 douyin-live.conf
当前房间 123456789
配置页面 http://0.0.0.0:8888/
打开直播间 123456789
直播间 主播名 roomId=... 状态=2 标题=...
生成签名
连接弹幕通道
已连接，开始打印弹幕
[弹幕] Lv3 观众A: 你好
[礼物] Lv5 观众B: 送出 小心心 x1（1钻石）
[播报] 观众A说你好
```

主播未开播时会打印“主播未开播，继续等待”。

## 常见问题

**配置页打不开**

确认程序已启动，并且 `8888` 端口没有被占用。OpenWrt 上检查防火墙是否放行该端口。

**获取 ttwid 失败 / HTTP 请求失败**

检查设备能否访问 `live.douyin.com`，以及代理、DNS、系统时间是否正确。

**签名失败**

确认 `sign.js` 或内置签名脚本可用。签名脚本过期后，需要更新 `sign.js` 并重新生成 `src/sign_embed.c`。

**DEVICE_BLOCKED**

握手被拒绝。可尝试更换 Cookie、更新签名脚本，或检查当前网络是否被限制。出现该错误后，程序会暂停重连，直到房间号被重新设置。

**签名校验失败**

程序会刷新 `ttwid` 后重连。若持续失败，更新 Cookie 和签名脚本。

**有弹幕但不播报**

检查 `tty` 是否填写、串口是否交叉连接、波特率是否为模块当前值，以及网页上的自动播报是否开启。

**收到的数据和发出去的一模一样**

这是串口环回或本地回显，不是模块应答。先确认 TX/RX 没有短接，再测忙闲查询。

**提示房间号无效**

房间号必须能提取出数字。空白表示清空当前房间。

## 注意事项

- 本程序只读取直播间公开推送的弹幕和礼物，不发送弹幕，也不控制直播间。
- Cookie 相当于登录凭证，只放在本地配置中，不要提交到 Git，不要发给他人。
- 抖音接口和签名算法可能变更，失效后需要更新签名脚本或连接参数。
- 语音播报依赖外部模块，模块供电不足时可能出现只播一个字或中途停止。
- 交叉编译路径写的是开发机本地 SDK 位置，其他人编译前需要按自己的环境修改 `Makefile`。

## 许可

本仓库中的业务代码按项目作者要求使用。`third_party/quickjs` 遵循其自带的 MIT 许可，详见 `third_party/quickjs/LICENSE`。
