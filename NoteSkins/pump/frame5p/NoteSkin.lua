local Noteskin = ... or {}

local OldRedir = Noteskin.Redir
Noteskin.Redir = function(sButton, sElement)
	sButton, sElement = OldRedir(sButton, sElement)
	if sElement == "Roll Body Active" or sElement == "Roll Body Inactive" then
		sElement = "Hold Body Active"
	end
	return sButton, sElement
end

return Noteskin
