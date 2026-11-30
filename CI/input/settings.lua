local frames = 0
return {
    engineHandlers = {
        onFrame = function()
            frames = frames + 1
            if frames == 30 then
                print('SETTINGS_READY')
            elseif frames > 30 then
                print('SETTINGS_FRAME')
                if frames % 15 == 0 then
                    print('SETTINGS_TICK')
                end
            end
        end,
    },
}
