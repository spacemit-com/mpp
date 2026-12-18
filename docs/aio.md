# AI / AO 音频采集与播放

AI（Audio Input）从声卡采集 PCM，AO（Audio Output）向声卡播放 PCM，两者都可以按通道做采样率转换。
接口声明在 `include/aio/ai_api.h`、`include/aio/ao_api.h`，实现在 `mpi/aio`，声卡访问由 ALSA 插件
`libaio_alsa_plugin.so`（`al/aio/alsa`）完成。

## 本版本的范围

已实现：

| 功能 | AI | AO |
| --- | --- | --- |
| 模块 | `AI_Init` `AI_DeInit` | `AO_Init` `AO_DeInit` |
| 设备属性 | `AI_SetDevAttr` `AI_GetDevAttr` | `AO_SetDevAttr` `AO_GetDevAttr` |
| 声卡选择 | `AI_SetMicAttr` `AI_GetMicAttr` | `AO_SetSpkAttr` `AO_GetSpkAttr` |
| 设备 | `AI_EnableDev` `AI_DisableDev` | `AO_EnableDev` `AO_DisableDev` |
| 通道 | `AI_EnableChn` `AI_DisableChn` `AI_QueryChnStat` | `AO_EnableChn` `AO_DisableChn` `AO_QueryChnStat` |
| 数据 | `AI_GetFrame` `AI_ReleaseFrame` | `AO_SendFrame` |
| 重采样 | `AI_EnableReSmp` `AI_DisableReSmp` | `AO_EnableReSmp` `AO_DisableReSmp` |
| 通道参数 | `AI_SetChnParam` `AI_GetChnParam` `AI_GetFd` | `AO_SetChnParam` `AO_GetChnParam` `AO_GetFd` |
| 音量/静音 | `AI_SetVolume` `AI_GetVolume` `AI_SetMute` `AI_GetMute` | `AO_SetVolume` `AO_GetVolume` `AO_SetMute` `AO_GetMute` |
| 通道音量/静音 | — | `AO_SetChnVolume` `AO_GetChnVolume` `AO_SetChnMute` `AO_GetChnMute` |
| 模拟增益 | `AI_SetAnalogGain` `AI_GetAnalogGain` | `AO_SetAnalogGain` `AO_GetAnalogGain` |
| 声道模式 | `AI_SetTrackMode` `AI_GetTrackMode` | `AO_SetTrackMode` `AO_GetTrackMode` |
| VQE | `AI_SetVqeAttr` `AI_GetVqeAttr` `AI_EnableVqe` `AI_DisableVqe` | `AO_SetVqeAttr` `AO_GetVqeAttr` `AO_EnableVqe` `AO_DisableVqe` |
| 编码器 | `AI_RegisterEncoder` `AI_UnRegisterEncoder` `AI_EnableEncChn` `AI_DisableEncChn` `AI_GetStream` `AI_ReleaseStream` | — |
| 解码器 | — | `AO_RegisterDecoder` `AO_UnRegisterDecoder` `AO_EnableDecChn` `AO_DisableDecChn` `AO_SendStream` `AO_SendStreamEx` |
| AEC 参考 | `AI_EnableAecRef` `AI_DisableAecRef`、`AI_GetFrame` 的参考帧 | — |
| 播放控制 | — | `AO_PauseChn` `AO_ResumeChn` `AO_ClearChnBuf` `AO_DrainChn` `AO_CancelDrainChn` `AO_SendEndOfStream` |
| 位置/延迟 | — | `AO_QueryDelay` `AO_QueryPlaybackPosition` |
| 设备发现/事件 | `AI_EnumDevices` `AI_GetEventFd` `AI_GetEvent` `AI_QueryControlCaps` | 同左（`AO_`） |
| 调试存文件 | `AI_SaveFile` `AI_QueryFileStatus` | — |

头文件里的接口都已实现。

## 构建

`mpi/aio` 随 `libspacemit_mpp.so` 一起编译，不依赖 ALSA。ALSA 插件只在找到 ALSA 开发文件
（`libasound2-dev`）时构建，找不到时跳过并在 cmake 输出里说明；此时 `AI_Init` / `AO_Init`
返回 `SYS_ERR_NOT_FOUND`。运行构建目录里的程序时用 `MPP_PLUGIN_DIR=<build>/lib` 指向插件，见
`al/readme.md`。

## 采集

```c
AioDevAttrS stAttr = {
    .eSampleRate = AUDIO_SAMPLE_RATE_16000, /* 必须是声卡支持的采样率 */
    .eBitWidth = AUDIO_BIT_WIDTH_16,
    .eSoundMode = AUDIO_SOUND_MODE_STEREO,
    .u32FrmNum = 4,          /* 声卡缓冲，单位是帧 */
    .u32PtNumPerFrm = 320,   /* 每帧点数，20 ms */
    .u32ChnCnt = 2,
};
MicAttrS stMic = {.stMicAttr = {.s32Dev = 2, .s32Chns = 2}}; /* 2 号声卡，见 /proc/asound/cards */
AudioFrameS stFrame;

AI_Init();
AI_SetMicAttr(0, &stMic);
AI_SetDevAttr(0, &stAttr);
AI_EnableDev(0);
AI_EnableChn(0, 0);
while (running) {
    if (AI_GetFrame(0, 0, &stFrame, NULL, 1000) != SYS_ERR_OK)
        continue;
    consume(stFrame.pu8Data, stFrame.u32Len); /* 指针只在 Release 之前有效 */
    AI_ReleaseFrame(0, 0, &stFrame, NULL);
}
AI_DisableChn(0, 0);
AI_DisableDev(0);
AI_DeInit();
```

- 帧的声道数、格式等于设备属性；`u64PTS` 是帧首样点的采集时刻（`CLOCK_MONOTONIC`，毫秒），
  `u32Seq` 连续递增。
- 每个通道最多排队 4 帧、最多同时借出 4 帧。队列满时丢弃最旧的未取帧，表现为 `u32Seq` 出现缺口，
  `AI_QueryChnStat` 的 `u64DroppedFrames` 增加。已借出的帧不会被覆盖。
- 同一设备可以使能多个通道，各自独立取帧；慢的通道只丢自己的帧。
- `AI_EnableAecRef` 之后，`AI_GetFrame` 的 `pstAecFrame` 同时返回与这一帧时间对齐的参考帧
  （AO 正在播放的 PCM，零拷贝带出，随帧用 `AI_ReleaseFrame` 一起归还）；AO 通道停用或
  还没有对应周期的数据时 `bValid = MPP_FALSE`。见“AEC 参考”。

完整示例：`sample/sample_ai_record.c`。

## 播放

```c
AO_Init();
AO_SetSpkAttr(0, &stSpk);
AO_SetDevAttr(0, &stAttr);
AO_EnableDev(0);      /* 先写入 u32FrmNum 帧静音，播放时钟从这里开始 */
AO_EnableChn(0, 0);
while (have_data) {
    fill(&stFrame);   /* 一帧 = 一个设备帧的时长；格式、声道数与设备一致 */
    AO_SendFrame(0, 0, &stFrame, AIO_BLOCK_INFINITE); /* 返回前已拷贝，缓冲可立即复用 */
}
AO_DisableChn(0, 0);
AO_DisableDev(0);
AO_DeInit();
```

- 发送队列深度是 4 × `u32FrmNum` 帧。队列满时：`AIO_NO_BLOCK` 返回 `SYS_ERR_FULL`，
  带超时返回 `SYS_ERR_TIMEOUT`，`AIO_BLOCK_INFINITE` 等到有空位。
- `AO_SendFrame` 成功只表示已入队。没有数据时设备播放静音而不会停，通道断流按**周期**记入
  `AO_QueryChnStat` 的 `u64UnderrunPeriods`：通道收到过数据之后，每个没有数据可播的周期加 1。
  暂停期间和流结束之后的空周期不计。
- 发完后用 `AO_DrainChn(0, 0, 超时)` 等最后一帧真正播完；成功会投递 `AUDIO_EVENT_DRAIN_DONE`。
  不带阻塞可以用 `AIO_NO_BLOCK`：还在排空时返回 `SYS_ERR_TIMEOUT`，排空继续。
  `AO_CancelDrainChn` 取消排空但保留队列；`AO_ClearChnBuf` 直接丢弃未播的数据。
- `AO_SendEndOfStream` 之后 `AO_SendFrame` 返回 `SYS_ERR_BUSY`，直到队列排空、流结束完成，
  下一次发送自动开始新的播放 epoch。
- `AO_PauseChn` 期间输出静音，队列保留、发送继续；`AO_ResumeChn` 接着播。
- 一个 AO 设备可以同时使能多个通道，输出按样点相加（混音），每个通道有独立的音量/静音和淡变。
  设备音量和声道模式作用在混音之后。单通道且没有处理时，PCM 逐比特直通。

完整示例：`sample/sample_ao_play.c`。

## 重采样

声卡往往只支持一两种采样率。设备属性必须填声卡支持的采样率，应用需要的采样率在通道上声明：

```c
AI_EnableReSmp(0, 0, AUDIO_SAMPLE_RATE_16000); /* 该通道输出 16 kHz 的帧 */
AO_EnableReSmp(0, 0, AUDIO_SAMPLE_RATE_16000); /* 该通道接收 16 kHz 的帧 */
```

- 必须在对应的 `EnableChn` 之前调用；通道已使能时调用返回 `SYS_ERR_INVAL`。声明一直有效，
  直到 `DisableReSmp` 或 `DeInit`。
- 通道的每帧点数是设备每帧点数按采样率比例换算后四舍五入的值，恒定不变。例如设备 48 kHz、
  960 点，通道 16 kHz 时每帧 320 点。比例不是整数时（48 kHz、1024 点 → 16 kHz 为 341.33 点）
  每帧仍是 341 点，余数累积到后面的帧里，不丢样点；这时 AI 偶尔一个设备周期多出或少出一帧。
  选能整除的每帧点数可以避免这种节奏变化。
- `AO_SendFrame` 的帧必须正好是通道的每帧点数、采样率字段等于声明的采样率。
- 支持的格式：`S16_LE`、`S24_4LE`、`S32_LE`、`F32_LE`。其他格式（`U8`、`S8`、`S24_3LE`）可以
  原样采集和播放，启用重采样时 `EnableChn` 返回 `SYS_ERR_INVAL`。
- 换算后的每帧点数超过 `MAX_AIO_POINT_NUM` 或整帧超过 `MAX_AUDIO_FRAME_LEN` 时 `EnableChn`
  返回 `SYS_ERR_INVAL`。
- 转换器是加窗 sinc 的带限插值（`mpi/aio/aio_resample.c`），降采样时兼作抗混叠滤波。
  采集帧的 PTS 仍是样点的采集时刻，但帧比不重采样时晚大约一帧送达；播放同理多大约一帧延迟。

## 编码器与解码器

内置编解码器不需要注册：G.711 A-law / µ-law、G.726（16/24/32/40 kbit/s，码字 LSB 优先，
同 RFC 3551 和 FFmpeg 的 `g726le`）、ADPCM（`ADPCM_TYPE_ORG_DVI4` 无头 nibble 流、
`ADPCM_TYPE_DVI4` 每帧 4 字节头、`ADPCM_TYPE_IMA` 每块 4 字节 WAV 头，块 8k+1 点）、
LPCM（S16LE 原样）。其他类型（如 AAC）需要先用 `AI_RegisterEncoder` / `AO_RegisterDecoder`
注册插件（各最多 8 个）；注销正在被通道使用的插件返回 `SYS_ERR_BUSY`。

### AI 编码器

```c
AiEncChnAttrS stEnc = {
    .eCodecType = AUDIO_CODEC_G711A,
    .u32PtNumPerFrm = 320,   /* 必须等于设备每帧点数 */
    .u32BufSize = 0,        /* 编码流环缓冲字节数，0 = 默认 */
    .pValue = NULL,         /* 内置编码器不用 */
};
AI_EnableEncChn(0, 0, &stEnc);     /* AI_EnableChn 之后 */
while (running) {
    if (AI_GetStream(0, 0, &stStream, 1000) == SYS_ERR_OK) {
        send(stStream.pu8Data, stStream.u32Len, stStream.u64PTS);
        AI_ReleaseStream(0, 0, &stStream);
    }
}
AI_DisableEncChn(0, 0);            /* 必须在 AI_DisableChn 之前 */
```

- 采集线程在 VQE 之后直接编码放入编码流队列，`AI_GetFrame` 的 PCM 输出不受影响，两路并行。
- 内置编码器要求通道输出为 `S16_LE` 单声道；立体声设备可以用通道映射取一个声道。
- 编码的是通道输出帧（开启重采样后是重采样之后的帧）；`AiEncChnAttrS` 的每帧点数仍按头文件
  要求填设备每帧点数。
- `u32BufSize` 为 0 时默认 4 帧编码输出大小；队列最多 64 帧，满了按 `eDropPolicy`
  丢最旧或丢最新，丢掉的帧在 `u32Seq` 上留下缺口。`AI_GetStream` / `AI_ReleaseStream`
  的零拷贝规则和 `AI_GetFrame` 相同。
- 外部插件的 `pfnEncodeFrm` 返回失败或输出异常时，该帧丢弃并投递 `AUDIO_EVENT_ERROR`
  （`s32Reason = AI_ERR_ENCODER`）。

### AO 解码器

```c
AoDecChnAttrS stDec = {
    .eCodecType = AUDIO_CODEC_G711A,
    .u32BufSize = 0,                 /* 输入缓冲字节数，默认 4096，最大 16384 */
    .eMode = AO_DEC_MODE_STREAM,     /* PACK：每次整包；STREAM：任意拆分 */
    .pValue = NULL,
};
AO_EnableDecChn(0, 0, &stDec);       /* AO_EnableChn 之后 */
AO_SendStream(0, 0, &stStream, MPP_TRUE);
AO_SendEndOfStream(0, 0, MPP_FALSE); /* 排空后重置解码器，便于连续播放下一段 */
AO_DrainChn(0, 0, 1000);
AO_DisableDecChn(0, 0);              /* 必须在 AO_DisableChn 之前 */
```

- 挂了解码器之后 `AO_SendFrame` 返回 `SYS_ERR_INVAL`，只能送编码数据。解码在调用
  `AO_SendStream` 的线程里内联执行，解出的帧进入发送队列；输出为 `S16_LE`，解码帧的采样率 /
  声道数与设备不一致时用 `AO_EnableReSmp` 归一化。
- `AO_DEC_MODE_PACK` 每次调用必须是一个或多个完整编码帧，不完整的包返回 `AO_ERR_DECODER`
  并清掉残留、重置解码器；这个包里已经解出的帧不会进入播放队列。`AO_DEC_MODE_STREAM`
  可以任意拆分，也可以只接收前缀。`AO_SendStreamEx` 用 `*pu32ConsumedBytes` 返回已接收的
  字节数，未接收的后缀需要重发。
- 外部解码插件的 `pfnDecodeFrm` 中 `*pu32OutLen` 是写入 `pu16OutBuf` 的总样点数（含所有
  声道），`*pu32Chns` 必须等于通道的声道数，`*ps32LeftByte` 返回未消费的输入字节数，输入
  不够一帧时返回 `AO_ERR_BUF_LACK`（PACK 模式下视为坏包）。
- `AO_SendStream` 不带阻塞：输入缓冲暂时放不下返回 `SYS_ERR_FULL`；单次载荷超过 `u32BufSize`
  （永远放不下）返回 `SYS_ERR_INVAL`。
- `AO_SendEndOfStream`：`bInstant = MPP_TRUE` 立即丢弃未解数据并重置解码器；
  `MPP_FALSE` 保留还没解出的数据，排空时继续解出并播放，队列播完后重置解码器、进入新的
  播放周期。不足一帧的尾部样点在流结束时丢弃，不会卡住排空。EOS 完成前新的发送返回
  `SYS_ERR_BUSY`。`AO_ClearChnBuf` 清发送队列的同时清解码缓冲并重置解码器。

## AEC 参考

`AI_EnableAecRef` 把 AO 通道正在播放的 PCM 接到 AI 通道作为回声消除参考（进程内共享环，
不经过内核）：

```c
AO_EnableChn(0, 0);
AI_EnableAecRef(0, 0, 0, 0); /* 必须在 AI_EnableChn 之前，AO 通道要先使能 */
AI_EnableChn(0, 0);
while ((AI_GetFrame(0, 0, &stFrame, &stAec, 1000)) == SYS_ERR_OK) {
    if (stAec.bValid)
        aec_feed(stAec.stRefFrame.pu8Data, stAec.stRefFrame.u32Len); /* 可选 */
    process(stFrame.pu8Data, stFrame.u32Len);
    AI_ReleaseFrame(0, 0, &stFrame, &stAec);
}
```

- AO 每个播放周期把该周期的 PCM 连同播放时间（PTS）写入共享环（32 个槽位，后写覆盖旧槽）；
  AI 按采集帧的 PTS 找时间对齐的槽，拷一份到采集帧的池里随 `AecFrameS.stRefFrame` 返回。
  参考帧的格式、采样率、声道数、每帧点数都是 AO 通道的；它是包含采集帧首样点 PTS 的那个
  播放周期，两侧每帧时长不同时只覆盖该周期。参考帧和采集帧一起用 `AI_ReleaseFrame` 归还。
- AO 通道停用后参考失效（`bValid = MPP_FALSE`），重新使能后自动恢复；`AI_DisableAecRef`
  必须在 `AI_DisableChn` 之前调用。
- 使用 VQE 内建 AEC 时不需要 `AI_EnableAecRef`，在 `AI_SetVqeAttr` 里把 AoDev/AoChn 指向 AO
  通道即可，见下一节。

## 异常处理

- 声卡溢出/欠载（XRUN）或被系统挂起：设备线程自动恢复并打印限频告警。采集恢复后的第一帧带
  `AUDIO_FRAME_DISCONTINUITY`，PTS 按实际时间跳变；播放恢复时重新写入起始静音，队列里的数据不丢。
- 声卡消失（如 USB 声卡被拔出）：阻塞中的 `AI_GetFrame` / `AO_SendFrame` 返回
  `AI_ERR_ABORTED` / `AO_ERR_ABORTED`，之后的调用同样返回。不会自动重连，需要
  `DisableDev` 后重新 `EnableDev`。
- `EnableDev` 的失败原因：声卡不存在 `SYS_ERR_NOT_FOUND`；被其他进程或另一个逻辑设备占用
  `SYS_ERR_BUSY`；声卡不支持所设的采样率、声道数或格式 `SYS_ERR_INVAL`，日志里会列出声卡实际
  支持的范围。
- 声卡按自己的硬件周期工作，周期可能比一帧大（例如最小 512 点）。`u32FrmNum × u32PtNumPerFrm`
  必须不小于「一个硬件周期 + 两帧 − 周期与帧长的最大公约数」（周期等于帧长时就是两帧），
  否则缓冲撑不到声卡下一次唤醒，播放会反复断。不满足时 `EnableDev` 直接返回
  `SYS_ERR_INVAL`，日志里给出需要的点数。遇到时加大 `u32FrmNum` 或 `u32PtNumPerFrm`。
- `DisableChn` / `DisableDev` 会唤醒阻塞的调用（返回 `ABORTED`）。停用时仍未归还的采集帧
  保持有效，归还后才释放；`DeInit` 时仍未归还的帧被直接释放并告警。

## 声卡的打开方式

`s32Dev` 是 ALSA 声卡号，打开的是 `hw:<卡号>,0`：直接访问硬件、独占、不做任何隐式转换。
系统音频服务（PipeWire、PulseAudio）正在使用同一块声卡时 `EnableDev` 返回 `SYS_ERR_BUSY`。

环境变量 `MPP_AI_PCM` / `MPP_AO_PCM` 可以把采集 / 播放的 PCM 名字换成别的，例如
`MPP_AO_PCM=plughw:1,0` 让 alsa-lib 做格式和声道转换。setuid 程序忽略这两个变量。

## 音量、静音、声道模式与 VQE

- 设备音量 `SetVolume` 是软件增益，范围 `-120..0 dB`（`-120` 即静音），作用于该设备所有通道混音之后。
- 通道音量 `AO_SetChnVolume` 只作用于该通道，在混音之前；`AO_SetChnMute` 独立于音量，
  两者都能带淡变（毫秒），淡变按播放进度推进，暂停时冻结。
- 静音期间帧照常流动，只是内容为 0，PTS 和序号保持连续。
- 声道模式（`AudioTrackMode`）作用在输出的左/右声道：交换、复制到两侧、混成单声道、单侧静音等。
  配置了通道映射的通道要求模式为 `NORMAL`。
- 模拟增益走声卡的 mixer 控件（`AudioControlCaps` 里报告为 `HW_GAIN_DB` / `HW_MUTE`）。
  声卡没有对应控件时 `Set/GetAnalogGain` 返回 `SYS_ERR_NOT_FOUND`，可先用
  `AI_QueryControlCaps` / `AO_QueryControlCaps` 查询支持范围。
- VQE 是进程内的软件处理链，顺序固定为 HPF → ANR → AEC → AGC → EQ → DRC（AO 只有
  HPF/ANR/AGC/EQ）。必须在 `EnableChn` 之前用 `SetVqeAttr` 配置，在 `EnableChn` 之后用
  `EnableVqe` 打开。ANR 是谱减法噪声抑制，AGC 是对准 -3 dBFS 的慢速自动增益，EQ 是
  10 段峰值滤波。VQE 需要浮点可处理的格式。
- AI 的 AEC 是分块频域自适应滤波（10 ms 块，尾长约 64 ms，双讲时降低步长）。掩码带
  `AIO_VQE_MASK_AEC` 时，`AI_SetVqeAttr` 的 AoDev/AoChn 必须指向已使能的 AO 通道；采集帧按
  PTS 取 AO 参考帧，两侧采样率不同时内部重采样，参考不可用时 AEC 退化为直通。AO 不支持 AEC。

## 通道参数、fd、事件与存文件

- `u32UsrFrmDepth`（AI）是用户最多同时借出的帧数，`u32QueueFrames` 是排队帧数，两者决定池大小；
  0 表示默认值 4。`eDropPolicy` 选丢最旧还是丢最新。
- 通道映射 `as32ChannelMap` 把输出声道 i 映射到输入声道 `as32ChannelMap[i]`，-1 表示静音，
  允许重复。要求设备声道模式与映射数量一致，且声道模式为 `NORMAL`。
- `AI_GetFd` / `AO_GetFd` 返回框架持有的事件 fd：AI 在“有帧可取”时可读，AO 在“发送队列有空位”时可读
  （两者都是电平语义：取空/送满后立即变为不可读），用 `POLLIN` 等待，适用于 select/poll/epoll；
  不要关闭或读取，数据路径仍用 `GetFrame` / `SendFrame`（`AIO_NO_BLOCK`）。
- `AI_GetEventFd` / `AO_GetEventFd` 是设备事件队列的 fd，用 `GetEvent` 取事件（XRUN、设备丢失、
  排空完成等）；队列满时丢最旧的事件，序号会留下缺口。
- `AI_SaveFile` 把通道 PCM 原样写入文件（调试用），达到 `u32FileSize` 后自动停止。

## 与头文件的已知差异

无。第一版里 `u64UnderrunPeriods` 按断流次数计的问题已随暂停/流结束接口一起改为按周期计。

## 测试

无硬件测试已注册到 CTest。它们把 `mpi/aio` 和一个可编程的假声卡后端（`test/aio/fake`）
链接在一起，由测试逐周期驱动并逐样点比对：

```sh
cmake -S . -B build -DBUILD_ROS2_EXAMPLES=OFF
cmake --build build --target test_aio_resample test_aio_ai test_aio_ao test_aio_concurrency test_aio_alloc test_aio_features test_aio_dsp test_aio_codec test_aio_media
ctest --test-dir build -R '^test_aio_' --output-on-failure
```

| 测试 | 内容 |
| --- | --- |
| `test_aio_resample` | 转换器：全部采样率组合的样点数、分块无关性、通带、混叠抑制；PCM 格式换算 |
| `test_aio_ai` | AI 生命周期、取帧、丢帧、借出帧的所有权、重采样、XRUN 和设备丢失 |
| `test_aio_ao` | AO 生命周期、起始静音、逐比特播放、断流、帧校验、重采样、XRUN 和设备丢失 |
| `test_aio_concurrency` | 多线程取帧/送帧、阻塞调用与停用竞争、运行中反复启停 |
| `test_aio_alloc` | 使能路径上每个内存分配点和线程创建失败时的回滚；使能通道的瞬间设备丢失 |
| `test_aio_features` | 新增接口：通道参数/映射、音量/静音/声道模式、VQE、存文件、事件、暂停/清空/排空/流结束、位置与延迟、通道音量、混音、fd、模拟增益 |
| `test_aio_dsp` | 增益与淡变、声道模式、HPF/EQ/AGC/DRC/ANR/AEC 与整条 VQE 链的频响和抑制量 |
| `test_aio_codec` | 内置编解码器：G.711、G.726、ADPCM、LPCM 的参考向量逐位比对、往返与参数校验 |
| `test_aio_media` | 编码器/解码器挂接（插件、内置编解码端到端、流队列、拆包与分包、EOS）与 AEC 参考通路、VQE AEC 回声抑制 |

真实声卡上的检查用 `test_aio_hw`（不注册到 CTest），用法见 `test/aio/test_aio_hw.c` 开头。
`controls` 子命令在真卡上跑音量/静音/暂停/清空/排空/混音/VQE/存文件/模拟增益这一组接口。
