# KickBass Balancer (giai đoạn 1)

## Build trên Windows
1. Cài Visual Studio 2022 Community (chọn "Desktop development with C++"), CMake và Git.
2. Giải nén, mở terminal trong thư mục này rồi chạy:
       cmake -B build
       cmake --build build --config Release
3. Chép thư mục `build\KickBass_artefacts\Release\VST3\KickBass Balancer.vst3`
   vào `C:\Program Files\Common Files\VST3`.

## Dùng trong FL Studio
1. Options > Manage plugins > Find installed plugins.
2. Route sub và bass mid vào một kênh BASS, gắn plugin lên kênh đó.
3. Chọn kênh kick, chuột phải vào mũi tên ở kênh BASS > Sidechain to this track.
4. Trong wrapper của plugin (biểu tượng bánh răng > Processing), ở mục sidechain input chọn kênh kick.
5. Chọn style, phát nhạc. Thấy "Kick: OK" và thanh cam nhảy là đã chạy.
   Thanh không nhảy đủ thì kéo Threshold xuống.
