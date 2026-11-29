首发原文链接：https://xiaoheihe.cn/app/bbs/link/186844872

##### 一、硬件部分

###### 1.1 硬件选型

&#x20;     主控：ESP32-S3 N16R8开发板（约25元）

&#x20;     屏幕：1.54寸TFT液晶屏（约13元）

&#x20;     其它：母对母杜邦线若干（约6元）

&#x20;     总计成本：约45元

###### 1.2 硬件连接

&#x09;屏幕		ESP32

&#x09;GND	GND

&#x09;VCC		3v3

&#x09;SLC		4

&#x09;SDA		5

&#x09;RES		6

&#x09;DC		7

&#x09;CS		15

&#x09;BLK		16

##### 二、软件部分

&#x09;Finished Product：打包好的成品

&#x09;|——>BongoCat\_1.0.0\_x64-setup.exe

&#x09;|——>target.bin

&#x09;|——>桌宠投屏工具.exe

&#x09;Source Code：源代码（AI写的屎山代码）

&#x09;flash-download-tools烧录工具：https://www.espressif.com.cn/zh-hans/tools-type/flash-download-tools，把target.bin烧录进单片机用的，有编译器的可以不用下

###### 2.1 配置WiFi

&#x09;烧录成功后，屏幕亮起并且开始尝试连接WiFI。此时还未配置WiFi，会提示WiFi连接失败，进入AP模式。

&#x09;AP模式下，界面从上到下会显示“热点名称”、“WiFI密码”、“IP地址”。

&#x20;      此时打开手机/电脑的WiFi，你会看到有个名称“BongoCat”的WiFi，点击连接，输入密码“12345678”。连接成功后，浏览器搜索IP地址进入WiFi配置页面。

&#x09;输入自己家的WiFi名称与密码，并且保证电脑与ESP32连接同一路由器。注意，ESP32不支持5G频段，仅支持2.4G频段。连接成功后，屏幕会显示Waiting for TCP。

###### 2\.2 前后端连接

&#x20;     打开Finished Product文件夹，双击运行BongoCat\_1.1.0\_x64-setup，下载BongoCat。相较于原版，在通用设置界面，新增“打开连接后端服务”开关（不用时可以关掉）

&#x09;打开Finished Product文件夹，双击运行桌宠投屏工具。若显示“BongoCat已连接”即为成功，屏幕上会显示桌宠模型。

&#x09;正常来说投屏工具会自动识别ESP32的IP，如果未能自动识别，也能手动输入，ESP32的IP会在小屏幕上显示。如果出现桌子错位，切换其它模型再切换回来就能恢复正常。 因为依托WiFi传输图像，所以WiFi质量一定要好，不然TCP容易断连。

&#x09;如果想要删除当前WiFi配置，长按开发板上的BOOT按键5s即可。
	即使隐藏猫咪也能正常投屏到小屏幕上。
<img width="240" height="240" alt="919d4c47925df69ad3c51fc4f048b858" src="https://github.com/user-attachments/assets/dbde5785-a927-4910-bda7-3d1406db68b7" />

